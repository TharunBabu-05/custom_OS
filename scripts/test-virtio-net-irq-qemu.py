"""Compare interrupt-driven and polled VirtIO-net in QEMU (kernel plan task 530).

Each phase boots the handoff-test kernel, selects `qnet irq off` or
`qnet irq on`, brings the link up with DHCP and runs TCPSRV.ELF echo servers
in the guest. The host then measures 200 small round trips and a 256 KiB
echo on one CPU, and four 256 KiB echo streams at once on four CPUs in the
multicore shell. With interrupts the round trip must be at least five times
shorter than with the 10 ms poll, every stream must echo exactly, and the
results are written to build/virtio-net-irq/results.json.
"""

import argparse
import json
from pathlib import Path
import runpy
import shutil
import socket
import statistics
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
STREAM = bytes(range(256)) * 1024


class Transcript:
    """Keeps every console line, because finished servers can share one."""

    def __init__(self):
        self.lines = []

    def capture(self, stream, emit):
        for line in stream:
            self.lines.append(line.decode(errors="replace").rstrip())
            emit(line)

    def assertion(self, marker):
        pass

    def missing(self, eof):
        pass

    def command(self, command):
        pass


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def boot(kernel, disk, cpus, ports):
    forwards = "".join(f",hostfwd=tcp:127.0.0.1:{host}-:{7000 + i}" for i, host in enumerate(ports))
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", str(cpus),
            "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false", "-device",
            "virtio-rng-device", "-device", "virtio-net-device,netdev=lan", "-netdev",
            f"user,id=lan,restrict=off{forwards}", "-device", "qemu-xhci,id=xhci,p3=0", "-drive",
            f"file={disk},if=none,format=raw,id=media", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def echo(port, data):
    """Send data and read the same bytes back; returns the seconds taken."""
    with socket.create_connection(("127.0.0.1", port), timeout=30) as connection:
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        received = bytearray()

        def reader():
            while len(received) < len(data):
                chunk = connection.recv(65536)
                if not chunk:
                    break
                received.extend(chunk)

        start = time.perf_counter()
        thread = threading.Thread(target=reader)
        thread.start()
        connection.sendall(data)
        thread.join(90)
        elapsed = time.perf_counter() - start
        assert bytes(received) == data, f"port {port}: echoed {len(received)} of {len(data)} bytes"
        return elapsed


def round_trips(port, count=200):
    with socket.create_connection(("127.0.0.1", port), timeout=30) as connection:
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        times = []
        for i in range(count):
            message = bytes([i % 251]) * 32
            start = time.perf_counter()
            connection.sendall(message)
            reply = b""
            while len(reply) < len(message):
                chunk = connection.recv(64)
                assert chunk, "connection closed during round trips"
                reply += chunk
            times.append((time.perf_counter() - start) * 1000)
            assert reply == message
        return times


def link_up(guest, mode):
    guest.wait("Kernel monitor ready")
    time.sleep(0.3)
    guest.check("irqinit", "GICv2 initialization")
    guest.check("timerstart", "Periodic physical timer started")
    guest.check("storageinit", "/boot: FAT32")
    guest.check(f"qnet irq {mode}", "virtio-net completions by")
    guest.check("qnet up", "virtio-net DHCP started.")
    for _ in range(60):
        line = guest.check("qnet", "virtio-net ")
        if "virtio-net ready" in line:
            assert f"irq={mode}" in line, line
            return
        time.sleep(0.5)
    raise AssertionError("virtio-net did not become ready")


def servers(guest, count):
    # TCPSRV prints the port in a second write, so the shell prompt can land
    # inside the line; wait for the prefix once per server.
    for i in range(count):
        guest.send(f"bg 90 /boot/TCPSRV.ELF {7000 + i} 90")
        guest.wait("tcpsrv: listening on port", 30)
        time.sleep(0.3)
    time.sleep(0.5)


def finish(guest, log, count):
    guest.send("waitall")
    guest.send("echo jobs-done")
    end = time.monotonic() + 90
    while guest.wait("jobs-done", max(1, end - time.monotonic())).strip() != "jobs-done":
        pass
    # Servers finishing together can print into one console line.
    echoed = sum(line.count("PASS: tcpsrv echoed ") for line in log.lines)
    assert echoed >= count, log.lines[-20:]
    log.lines.clear()
    guest.send("exit")
    guest.wait("App resources restored", 60)
    status = guest.check("qnet", "virtio-net ready")
    return int(status.split(" irqs=")[1].split()[0])


def single_cpu(kernel, image, directory, mode):
    disk = Path(directory) / f"single-{mode}.img"
    shutil.copyfile(image, disk)
    port = free_port()
    log = Transcript()
    with boot(kernel, disk, 1, [port]) as process:
        guest = Console(process, log)
        try:
            link_up(guest, mode)
            guest.check("appshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 1)
            times = round_trips(port)
            irqs = finish(guest, log, 1)
            guest.check("appshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 1)
            seconds = echo(port, STREAM)
            irqs = finish(guest, log, 1)
        finally:
            process.kill()
            process.wait()
    return {"median_ms": round(statistics.median(times), 3), "p90_ms": round(sorted(times)[179], 3),
            "stream_kib_s": round(len(STREAM) / seconds / 1024), "irqs": irqs}


def four_cpus(kernel, image, directory, mode):
    disk = Path(directory) / f"four-{mode}.img"
    shutil.copyfile(image, disk)
    ports = [free_port() for _ in range(4)]
    log = Transcript()
    with boot(kernel, disk, 4, ports) as process:
        guest = Console(process, log)
        try:
            link_up(guest, mode)
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.check("appsmpshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            servers(guest, 4)
            results = [None] * 4

            def stream(index):
                results[index] = echo(ports[index], STREAM)

            start = time.perf_counter()
            threads = [threading.Thread(target=stream, args=(i,)) for i in range(4)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join(120)
            elapsed = time.perf_counter() - start
            assert all(results), results
            irqs = finish(guest, log, 4)
        finally:
            process.kill()
            process.wait()
    return {"total_kib_s": round(4 * len(STREAM) / elapsed / 1024), "seconds": round(elapsed, 2), "irqs": irqs}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    kernel, image = options.kernel.resolve(), options.image.resolve()
    record = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        for mode in ("off", "on"):
            record[mode] = {"one_cpu": single_cpu(kernel, image, directory, mode),
                            "four_cpus": four_cpus(kernel, image, directory, mode)}
    output = ROOT / "build/virtio-net-irq"
    output.mkdir(parents=True, exist_ok=True)
    (output / "results.json").write_text(json.dumps(record, indent=2) + "\n")
    polled, irq = record["off"], record["on"]
    assert polled["one_cpu"]["irqs"] == 0 and irq["one_cpu"]["irqs"] > 100, record
    assert irq["one_cpu"]["median_ms"] * 5 <= polled["one_cpu"]["median_ms"], record
    assert irq["four_cpus"]["irqs"] > 0, record
    print(f"PASS: VirtIO-net by IRQ: round trip median {irq['one_cpu']['median_ms']} ms "
          f"(10 ms poll: {polled['one_cpu']['median_ms']} ms), one stream {irq['one_cpu']['stream_kib_s']} KiB/s "
          f"(poll {polled['one_cpu']['stream_kib_s']}), four streams on four CPUs "
          f"{irq['four_cpus']['total_kib_s']} KiB/s (poll {polled['four_cpus']['total_kib_s']}); "
          "build/virtio-net-irq/results.json.", flush=True)


if __name__ == "__main__":
    main()
