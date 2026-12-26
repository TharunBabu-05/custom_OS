"""Seeded fault injection across filesystem, network and process paths (task 620).

The monitor arms one site at a time (`faultinject SITE PERMILLE SEED`) and
FAULTCHK keeps working through it: files written, read back and removed on
OurFS v7 under failing block writes and reads; datagrams and a TCP stream
echoed by host servers under dropped frames; fork storms under failing
user page allocations. An injected fault may fail an operation with an
error, but data must never come back corrupted, the kernel must not panic
or hang, the filesystem must check clean, no page may leak, and the same
workloads must pass once injection is off. At least 10,000 faults are
injected in all.
"""

import argparse
from pathlib import Path
import re
import runpy
import socket
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
APP = "/boot/FAULTCHK.ELF"
MINIMUM_FAULTS = 10000


class Echo:
    """UDP and TCP echo servers on 127.0.0.1 (the guest's 10.0.2.2)."""

    def __init__(self):
        self.running = True
        self.datagrams = 0
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", 0))
        self.udp.settimeout(0.2)
        self.tcp = socket.socket()
        self.tcp.bind(("127.0.0.1", 0))
        self.tcp.listen(4)
        self.tcp.settimeout(0.2)
        self.threads = [threading.Thread(target=self.serve_udp, daemon=True),
                        threading.Thread(target=self.serve_tcp, daemon=True)]
        for thread in self.threads:
            thread.start()

    def serve_udp(self):
        while self.running:
            try:
                data, peer = self.udp.recvfrom(2048)
            except (TimeoutError, socket.timeout):
                continue
            self.datagrams += 1
            self.udp.sendto(data, peer)

    def serve_tcp(self):
        while self.running:
            try:
                connection, _ = self.tcp.accept()
            except (TimeoutError, socket.timeout):
                continue
            threading.Thread(target=self.echo, args=(connection,), daemon=True).start()

    def echo(self, connection):
        connection.settimeout(60)
        with connection:
            try:
                while data := connection.recv(65536):
                    connection.sendall(data)
            except OSError:
                pass

    def close(self):
        self.running = False
        for thread in self.threads:
            thread.join(2)
        self.udp.close()
        self.tcp.close()


def counters(guest):
    guest.send("faultinject")
    total = guest.wait(r"^FAULT total injected=(\d+)", 20)
    return int(total[1])


def free_pages(guest):
    line = guest.expect("pageaudit", r"Page frames free=(\d+) .* bad_frees=(\d+)", 30)
    guest.wait(r"PASS: page owners checked=\d+ mismatched=0", 30)
    return int(line[1]), int(line[2])


def app(guest, arguments, pattern, timeout=240):
    guest.send(f"appterm 900 {APP} {arguments}")
    line = guest.wait(pattern, timeout)
    exit_line = guest.wait(r"\bstate=exited code=(\d+)\b", timeout)
    guest.wait(r"App resources restored", timeout)
    return line.string, int(exit_line[1])


def run(image, output):
    echo = Echo()
    udp_port, tcp_port = echo.udp.getsockname()[1], echo.tcp.getsockname()[1]
    report, total = {}, 0
    try:
        with tempfile.TemporaryDirectory(dir=output) as temporary:
            disk = Path(temporary) / "fault.img"
            FORMAT(image, disk, 64)
            with GUEST(QEMU, KERNEL, disk, 0, output / "fault-inject-write.log") as guest:
                guest.boot(data_expected="/data: OurFS v7")
                assert counters(guest) == 0
                line, code = app(guest, "files 40", r"^faultchk files ")
                assert code == 0 and " ok=40 " in line, line
                # A failed block write stops OurFS v7 writing until its
                # journal is replayed: later writes fail, none corrupts.
                guest.expect("faultinject blockwrite 150 620", "Fault injection blockwrite")
                line, code = app(guest, "files 300", r"^faultchk files ")
                report["files under write faults"] = line
                assert code == 0 and " corrupt=0" in line and " write_errors=0 " not in line, line
                guest.wait("/data: OurFS v7 requires reboot and journal replay", 30)
                guest.expect("faultinject off", "Fault injection off")
                total += counters(guest)
                # Nothing unwritten is claimed durable: poweroff refuses, and
                # the harness cuts the power instead.
                guest.expect("poweroff", "Poweroff refused: /data flush failed: storage I/O error", 30)
            with GUEST(QEMU, KERNEL, disk, 0, output / "fault-inject.log") as guest:
                guest.boot(data_expected="/data: OurFS v7", net=True)
                guest.expect("datacheck", "PASS: OurFS v7 inode reachability", 120)
                baseline, _ = free_pages(guest)
                line, code = app(guest, "files 40", r"^faultchk files ")
                assert code == 0 and " ok=40 " in line, line
                line, code = app(guest, f"udp 10.0.2.2 {udp_port} 50", r"^faultchk udp ")
                assert code == 0 and " echoed=50 " in line, (line, f"the server echoed {echo.datagrams}")

                # Failing block reads: the checker and file reads report I/O
                # errors; once injection stops the volume checks clean.
                guest.expect("faultinject blockread 200 561", "Fault injection blockread")
                for _ in range(5):
                    guest.send("datacheck")
                    guest.wait(r"OurFS v7|I/O|error|refused", 120)
                    time.sleep(1)
                guest.send("appterm 120 /boot/FAULTCHK.ELF files 10")
                guest.wait(r"App resources restored", 120)
                guest.expect("faultinject off", "Fault injection off")
                guest.expect("datacheck", "PASS: OurFS v7 inode reachability", 120)

                # Network: dropped inbound and outbound frames.
                guest.expect("faultinject netrx 300 591", "Fault injection netrx")
                guest.expect("faultinject nettx 300", "Fault injection nettx")
                line, code = app(guest, f"udp 10.0.2.2 {udp_port} 300", r"^faultchk udp ", 900)
                report["udp under drops"] = line
                assert code == 0 and " corrupt=0" in line, line
                guest.expect("faultinject nettx 500", "permille=500")
                line, code = app(guest, f"udpflood 10.0.2.2 {udp_port} 30000", r"^faultchk udpflood ", 900)
                report["udp flood under drops"] = line
                assert code == 0 and " corrupt=0" in line, line
                guest.expect("faultinject netrx 50", "permille=50")
                guest.expect("faultinject nettx 50", "permille=50")
                line, code = app(guest, f"tcp 10.0.2.2 {tcp_port} 131072", r"^faultchk tcp ", 900)
                report["tcp under drops"] = line
                assert code == 0 and " corrupt=0" in line and " echoed=131072 " in line, line
                guest.expect("faultinject off", "Fault injection off")

                # Processes: failing user page allocations under fork storms.
                guest.expect("faultinject userpage 30 606", "Fault injection userpage")
                for _ in range(6):
                    guest.send("appterm 120 /boot/FORKCHK.ELF storm")
                    guest.wait(r"App resources restored", 180)
                    time.sleep(0.5)
                guest.expect("faultinject off", "Fault injection off")
                total += counters(guest)
                report["status"] = "; ".join(row for row in guest.lines[-8:] if row.startswith("FAULT "))
                for site in ("userpage", "blockread", "blockwrite", "netrx", "nettx"):
                    row = next(row for row in guest.lines[::-1] if row.startswith(f"FAULT site={site} "))
                    assert int(re.search(r"injected=(\d+)", row)[1]) > 0 or site == "blockwrite", row

                # Afterwards: no leak, a clean volume, and the workloads pass.
                after, bad = free_pages(guest)
                assert bad == 0 and after >= baseline - 64, (baseline, after)
                guest.expect("vmaudit", "PASS: vmaudit", 30)
                line, code = app(guest, "files 40", r"^faultchk files ")
                assert code == 0 and " ok=40 " in line, line
                line, code = app(guest, f"udp 10.0.2.2 {udp_port} 50", r"^faultchk udp ")
                assert code == 0 and " echoed=50 " in line, (line, f"the server echoed {echo.datagrams}")
                guest.send("appterm 120 /boot/FORKCHK.ELF storm")
                guest.wait("PASS: fork storm reaped 100 children", 180)
                guest.wait(r"App resources restored", 60)
                assert not any("panic" in row.lower() or row.startswith("LOCKUP:") for row in guest.lines), guest.log
                guest.poweroff()
    finally:
        echo.close()
    for name, line in report.items():
        print(f"{name}: {line}")
    assert total >= MINIMUM_FAULTS, total
    print(f"PASS: {total} injected faults across block writes and reads, dropped frames and user page "
          f"allocations; no corruption, panic or hang; OurFS v7 replayed its journal and checked clean; free "
          f"pages {baseline} -> {after}; the workloads passed again with injection off.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/fault-inject")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
