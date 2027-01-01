"""Continuous NTP time sync in QEMU (task 591).

A host NTP server serves a clock that runs 100 ppm fast and starts at
2027-01-01, so the guest must step once and then slew and tune its
frequency. The server measures the guest's error directly: each request
carries the guest's transmit time, compared with the server's clock when
the request arrives. That difference also holds the request's one-way
transit, which QEMU's user networking on Windows often stretches to a
15.6 ms host timer tick, so for each burst of four requests the fastest one
bounds the guest's error (as NTP's own minimum-delay filter does). After
the convergence period every burst must be within 5 ms, the guest must report a single step, a frequency near
+100 ppm and state=sync, and its transmit times must never go backward.

    python scripts/test-ntp-qemu.py [--minutes 30] [--converge-minutes 4]
"""

import argparse
from pathlib import Path
import re
import runpy
import socket
import struct
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
RATE_PPM = 100
START = 1798761600  # 2027-01-01T00:00:00Z
NTP_EPOCH = 2208988800
BUDGET_MS = 5.0


class Server:
    """An NTP server whose clock runs RATE_PPM fast from START."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.origin = time.perf_counter_ns()
        self.samples = []  # (elapsed_s, guest_t1_ns, server_t2_ns)
        self.running = True
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def now_ns(self):
        elapsed = time.perf_counter_ns() - self.origin
        return START * 10**9 + elapsed + elapsed * RATE_PPM // 10**6

    @staticmethod
    def stamp(ns):
        seconds, part = divmod(ns, 10**9)
        return struct.pack("!II", (seconds + NTP_EPOCH) & 0xFFFFFFFF, (part << 32) // 10**9)

    @staticmethod
    def unstamp(raw):
        seconds, fraction = struct.unpack("!II", raw)
        if seconds < 3155673600:
            seconds += 1 << 32
        return (seconds - NTP_EPOCH) * 10**9 + (fraction * 10**9 >> 32)

    def serve(self):
        while self.running:
            try:
                request, peer = self.sock.recvfrom(512)
            except (TimeoutError, socket.timeout):
                continue
            received = self.now_ns()
            if len(request) != 48 or request[0] & 7 != 3:
                continue
            t1 = request[40:48]
            if t1 != bytes(8):
                self.samples.append(((time.perf_counter_ns() - self.origin) / 1e9, self.unstamp(t1), received))
            header = bytes([0x24, 1, 4, 0xEC]) + bytes(8) + b"LOCL"
            reply = header + self.stamp(received) + t1 + self.stamp(received) + self.stamp(self.now_ns())
            self.sock.sendto(reply, peer)

    def close(self):
        self.running = False
        self.thread.join(2)
        self.sock.close()


def run(kernel, minutes, converge_minutes):
    server = Server()
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
            "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
            "-device", "virtio-rng-device", "-device", "virtio-net-device,netdev=lan", "-netdev", "user,id=lan"]
    statuses = []
    try:
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready", 120)
                time.sleep(0.5)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("qnet up", "virtio-net DHCP started", 30)
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    if "virtio-net ready" in guest.check("qnet", "virtio-net "):
                        break
                    time.sleep(0.5)
                else:
                    raise RuntimeError("virtio-net did not come up")
                time.sleep(0.5)
                guest.check(f"ntp start 10.0.2.2 {server.port} 16", "NTP started")
                end = time.monotonic() + minutes * 60
                while time.monotonic() < end:
                    time.sleep(min(60, max(0, end - time.monotonic())))
                    statuses.append(guest.check("ntp", "NTP server=", 20).strip())
                    print(f"{(minutes * 60 - (end - time.monotonic())) / 60:5.1f} min: {statuses[-1]}", flush=True)
                utc = guest.check("utc", "UTC ", 20)
                guest.check("ntp stop", "NTP stopped", 20)
            finally:
                process.kill()
                process.wait()
    finally:
        server.close()
    final = statuses[-1]
    fields = dict(re.findall(r"(\w+)=(-?[\w.:]+)", final))
    assert fields["state"] == "sync", final
    assert fields["steps"] == "1", final
    assert abs(int(fields["freq_ppb"]) - RATE_PPM * 1000) < 20000, final
    assert "source=ntp" in utc and re.search(r"UTC 2027-01-01T", utc), utc
    # Before the first step the guest stamps requests with its boot counter.
    times = [t1 for _, t1, _ in server.samples if START * 10**9 <= t1 < (START + 86400) * 10**9]
    assert all(b >= a for a, b in zip(times, times[1:])), "guest transmit times went backward"
    # Group requests into bursts (under 2 s apart); t1 - t2 is the error
    # minus the transit, so the largest value in a burst is the tightest.
    bursts, last = [], None
    for at, t1, t2 in server.samples:
        if at < converge_minutes * 60 or not START * 10**9 <= t1:
            continue
        if last is None or at - last > 2:
            bursts.append([])
        bursts[-1].append((t1 - t2) / 1e6)
        last = at
    settled = [(max(burst), min(burst)) for burst in bursts]
    assert len(settled) >= (minutes - converge_minutes) * 60 // 16 * 0.8, (len(settled), len(server.samples))
    worst = max(abs(best) for best, _ in settled)
    errors = sorted(abs(best) for best, _ in settled)
    median = errors[len(errors) // 2]
    slowest = min(low for _, low in settled)
    assert worst < BUDGET_MS, {
        "violating_bursts_ms": [[round(value, 3) for value in burst]
                                for burst in bursts if abs(max(burst)) >= BUDGET_MS],
        "budget_ms": BUDGET_MS,
        "final_status": final,
    }
    print(f"PASS: over {minutes:g} minutes against a host NTP server running {RATE_PPM} ppm fast, the guest stepped "
          f"once, then slewed; after {converge_minutes:g} minutes all {len(settled)} bursts were within "
          f"{worst:.3f} ms (median {median:.3f} ms, budget {BUDGET_MS:g} ms; the slowest single request's transit "
          f"added {-slowest:.1f} ms) and it settled at "
          f"freq_ppb={fields['freq_ppb']}.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--minutes", type=float, default=30)
    parser.add_argument("--converge-minutes", type=float, default=4)
    args = parser.parse_args()
    run(args.kernel, args.minutes, args.converge_minutes)


if __name__ == "__main__":
    main()
