"""Check the guest debugger, crash file and defensive syscall fixture in QEMU."""

import argparse
from collections import deque
import json
import os
from pathlib import Path
import queue
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def record_metric(name, value, unit, better, gate=False):
    """Append one result to $OUROS_METRICS_FILE for scripts/perf-history.py (task 621).

    better is "lower" or "higher". gate marks a metric whose value does not
    depend on runner speed (a ratio measured in one run): only those fail a
    run that regresses; raw times are tracked and reported."""
    path = os.environ.get("OUROS_METRICS_FILE")
    if not path or better not in ("lower", "higher"):
        return
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    with open(path, "a", encoding="utf-8") as out:
        out.write(json.dumps({"name": name, "value": float(value), "unit": unit, "better": better,
                              "gate": bool(gate)}) + "\n")
GDB = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gdb.exe"))


class Console:
    def __init__(self, process, evidence=None, lockups=False):
        self.process = process
        self.evidence = evidence
        # A lockup report from a working kernel fails the test (task 585),
        # unless the test seeds lockups on purpose.
        self.lockups = lockups
        self.output = queue.Queue()
        self.recent = deque(maxlen=25)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        def emit(line):
            self.output.put(line.decode(errors="replace").rstrip())

        if self.evidence:
            self.evidence.capture(self.process.stdout, emit)
        else:
            for line in self.process.stdout:
                emit(line)
        self.output.put(None)

    def wait(self, marker, timeout=20):
        deadline = time.monotonic() + timeout
        eof = False
        while time.monotonic() < deadline:
            try:
                line = self.output.get(timeout=max(0, deadline-time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                eof = True
                break
            self.recent.append(line)
            if "FAIL: SVCFUZZ" in line:
                raise RuntimeError(line)
            if line.startswith("LOCKUP: ") and not self.lockups:
                raise RuntimeError("Unexpected lockup report:\n" + "\n".join(self.recent))
            if marker in line:
                if self.evidence:
                    self.evidence.assertion(marker)
                return line
        if self.evidence:
            self.evidence.missing(eof)
        raise RuntimeError(f"Missing {marker!r}:\n" + "\n".join(self.recent))

    def send(self, command):
        for byte in (command+"\r\n").encode("ascii"):
            self.process.stdin.write(bytes([byte]))
            self.process.stdin.flush()
            time.sleep(0.015)

    def check(self, command, marker, timeout=20):
        self.send(command)
        return self.wait(marker, timeout)


def inspect_cores(disk, expected):
    raw = disk.read_bytes()
    start = int.from_bytes(raw[470:474], "little") * 512
    assert start, "No /data partition in test fixture"
    seen = set()
    for at in range(start, len(raw), 512):
        if raw[at:at+7] != b"\x7fELF\x02\x01\x01":
            continue
        if struct.unpack_from("<HH", raw, at+16) != (4, 183):
            continue
        assert struct.unpack_from("<QI", raw, at+32) == (64, 0)
        assert struct.unpack_from("<I", raw, at+64)[0] == 4
        note = at + struct.unpack_from("<Q", raw, at+72)[0]
        assert struct.unpack_from("<III", raw, note) == (5, 392, 1)
        assert raw[note+12:note+17] == b"CORE\0"
        assert struct.unpack_from("<Q", raw, note+20+368)[0] != 0
        pid = struct.unpack_from("<I", raw, note+20+32)[0]
        seen.add("user" if pid else "kernel")
    assert expected <= seen, f"Missing AArch64 ELF cores: {expected-seen}"


def local_port():
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        return reserved.getsockname()[1]


def gdb_run(kernel, port, commands, after_resume=None):
    gdb = [GDB, "-batch", "-nx", kernel]
    if os.environ.get("OUROS_TRACE_RSP"):
        gdb.extend(["-ex", "set debug remote 1"])
    gdb.extend(["-ex", f"target remote 127.0.0.1:{port}"])
    for command in commands:
        gdb.extend(["-ex", command])
    with tempfile.TemporaryFile() as log, subprocess.Popen(gdb, stdout=log, stderr=subprocess.STDOUT) as process:
        try:
            if after_resume:
                after_resume()
            process.wait(timeout=20)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        log.seek(0)
        output = log.read().decode(errors="replace")
        if process.returncode:
            raise RuntimeError(output)
        return output


def reset(port):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as connection, connection.makefile("rwb") as stream:
        assert "QMP" in json.loads(stream.readline())
        for command in ("qmp_capabilities", "system_reset"):
            stream.write(json.dumps({"execute": command}).encode() + b"\n")
            stream.flush()
            while True:
                reply = json.loads(stream.readline())
                if "event" in reply:
                    continue
                assert "return" in reply, reply
                break


def run(kernel, image, only):
    port = local_port()
    qmp = local_port()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "diagnostics.img"
        shutil.copyfile(image, disk)
        args = [QEMU, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
                "-smp", "4", "-m", "256", "-display", "none", "-monitor", "none", "-net", "none",
                "-serial", "stdio", "-serial", f"tcp:127.0.0.1:{port},server=on,wait=off",
                "-qmp", f"tcp:127.0.0.1:{qmp},server=on,wait=off",
                "-kernel", kernel.with_suffix(".bin"), "-append", "ouros.startup=monitor ouros.debug=on ouros.crash=on",
                "-device", "qemu-xhci,id=xhci,p3=0", "-drive", f"file={disk},if=none,format=raw,id=fixture",
                "-device", "usb-storage,bus=xhci.0,drive=fixture"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                if only in ("debug", "all"):
                    guest.check("debugbreak", "GDB RSP waiting on UART1")
                    output = gdb_run(kernel, port, ["x/i $pc", "stepi", "hbreak console_write", "continue",
                                                   "info registers x0 pc", "maintenance packet m0,4", "detach"])
                    print(output)
                    if "Breakpoint 1," not in output or "<console_write>" not in output or "E0e" not in output:
                        raise RuntimeError("GDB breakpoint, step or unmapped read failed")
                    print("PASS: real GDB register/memory reads, step, hardware breakpoint and detach.")
                if only in ("debug", "crash", "fuzz", "panic", "all"):
                    guest.check("storageinit", "/boot: FAT32")
                    guest.check("datainit", "/data:")
                    guest.check("irqinit", "GICv2 initialization")
                    guest.check("timerstart", "Periodic physical timer started")
                if only in ("debug", "all"):
                    guest.check("debugbreak", "GDB RSP waiting on UART1")

                    def launch_el0():
                        guest.wait("GDB RSP continued.")
                        guest.send("appterm 5 /boot/HELLO.ELF")

                    # The image fixture's static HELLO entry follows the ELF headers.
                    output = gdb_run(kernel, port, ["hbreak *0x20000000b0", "continue", "x/i $pc", "stepi",
                                                   "info registers pc cpsr", "detach"], launch_el0)
                    print(output)
                    if "Breakpoint 1, 0x00000020000000b0" not in output or "0x20000000b4" not in output:
                        raise RuntimeError("GDB EL0 breakpoint/step failed")
                    guest.wait("Hello from an OurOS EL0 application.")
                    guest.wait("cleanup=restored")
                    print("PASS: real GDB broke and stepped inside an EL0 executable.")
                if only in ("crash", "all"):
                    guest.send("appterm 5 /boot/FAULT.ELF")
                    guest.wait("EL0 crash /boot/FAULT.ELF")
                    guest.wait("app_main+")
                    guest.wait("ELF core saved to /data/user.core")
                    print("PASS: symbolic EL0 backtrace and persistent core.")
                if only in ("fuzz", "all"):
                    abi = (ROOT / "include/user_abi.h").read_text()
                    ids = re.findall(r"\bUOS_SYS_\w+\s*=\s*(\d+)", abi)
                    passes = f"PASS: SVCFUZZ covered {len(ids)} syscall IDs"
                    guest.check("smpstart", "Secondary CPUs online=3")
                    guest.check("smpirq on", "Secondary SGI routes ready")
                    guest.send("appmulti -t 15 " + " ".join(["/boot/SVCFUZZ.ELF"]*4))
                    for _ in range(4):
                        guest.wait(passes, 24)
                    activity = guest.wait("Multicore EL0 workers=3 peak=4")
                    print(activity)
                    for index in range(4):
                        guest.wait(f"process={index} path=/boot/SVCFUZZ.ELF state=exited code=0")
                    guest.wait("App resources restored")
                    guest.check("smpirq off", "Secondary SGI routes released")
                    guest.check("smpstop", "Secondary CPU stacks released")
                    print("PASS: all four isolated syscall fixtures exited and restored resources.")
                if only in ("panic", "all"):
                    guest.send("fault")
                    guest.wait("EL1 crash")
                    guest.wait("kernel_main+")
                    reset(qmp)
                    guest.wait("Kernel monitor ready")
                    guest.check("storageinit", "/boot: FAT32")
                    guest.send("datainit")
                    guest.wait("ELF core saved to /data/kernel.core")
                    print("PASS: symbolic EL1 panic and retained core published after warm reset.")
            finally:
                process.kill()
                process.wait()
        if only in ("panic", "crash", "all"):
            inspect_cores(disk, {"kernel", "user"} if only == "all" else {"kernel" if only == "panic" else "user"})
            print("PASS: AArch64 ELF core and NT_PRSTATUS read back from the disk image.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    parser.add_argument("--only", choices=("all", "debug", "crash", "fuzz", "panic"), default="all")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.only)
