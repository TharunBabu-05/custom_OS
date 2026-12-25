"""SMP soak: repeat mixed kernel workloads on four CPUs for a set time (kernel plan task 561).

Each iteration runs six FPCHK processes across four CPUs (live FP/SIMD
migration), ten offline and online cycles of one CPU, a 100-child fork
storm, the page owner audit and vmaudit. Any FAIL line, missing marker or
contained-fault report stops the soak. Free pages are compared between the
first and the last iteration, so a slow leak fails it too.

    python scripts/soak-smp-qemu.py IMAGE --minutes 10      (CI)
    python scripts/soak-smp-qemu.py IMAGE --minutes 720     (the 12-hour run)
"""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
# Six programs print on four CPUs at once, so count the monitor's
# per-process exit lines, which it prints one after another.
FPCHK_DONE = "path=/boot/FPCHK.ELF state=exited code=0"
LEAK_PAGES = 64


class Log:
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


def free_pages(guest, log):
    mark = len(log.lines)
    guest.check("cat /proc/vmstat", "thp_fallbacks", 20)
    time.sleep(0.5)
    return int(re.search(r"^nr_free_pages (\d+)$", "\n".join(log.lines[mark:]), re.M)[1])


def iteration(guest, log):
    # Type only into an idle monitor: input sent while it prints can be lost.
    mark = len(log.lines)
    guest.send("appmulti -t 30 -n 6 /boot/FPCHK.ELF")
    guest.wait("Multicore EL0 workers=", 120)
    guest.wait("App resources restored", 60)
    time.sleep(0.5)
    cycle = guest.check("cpu cycle 0x2 10", "CPU cycle", 120)
    time.sleep(0.5)
    guest.check("appterm 120 /boot/FORKCHK.ELF storm", "PASS: fork storm reaped 100 children", 140)
    guest.wait("App resources restored", 60)
    time.sleep(0.5)
    audit = guest.check("pageaudit", "page owners checked=", 30)
    time.sleep(0.5)
    vm = guest.check("vmaudit", "vmaudit audits=", 30)
    time.sleep(0.5)
    text = "\n".join(log.lines[mark:])
    exits = [line for line in log.lines[mark:] if "path=/boot/FPCHK.ELF" in line]
    assert text.count(FPCHK_DONE) == 6, (f"{text.count(FPCHK_DONE)} of 6 FPCHK runs exited 0", exits)
    assert "FAIL: FP/SIMD" not in text, "an FPCHK register check failed"
    assert cycle.startswith("PASS"), cycle
    assert "PASS: page owners checked=" in audit and " mismatched=0" in audit, audit
    assert "PASS: vmaudit" in vm, vm
    assert "FAIL" not in text and "NOT PROTECTED" not in text, [line for line in log.lines[mark:] if "FAIL" in line]
    del log.lines[:mark]


def run(kernel, image, minutes):
    log = Log()
    iterations, first, last = 0, None, None
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "soak.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("smpstart", "Secondary CPUs online=3", 30)
                guest.check("smpirq on", "Secondary SGI routes ready")
                guest.check("proclimits 8 3", "Process capacity: foreground=8")
                deadline = time.monotonic() + minutes * 60
                while time.monotonic() < deadline or not iterations:
                    try:
                        iteration(guest, log)
                    except (AssertionError, RuntimeError):
                        print("\n".join(log.lines[-30:]), flush=True)
                        raise
                    iterations += 1
                    free = free_pages(guest, log)
                    first = free if first is None else first
                    last = free
                    print(f"soak iteration {iterations}: free_pages={free}", flush=True)
            finally:
                process.kill()
                process.wait()
    assert first - last <= LEAK_PAGES, f"free pages fell from {first} to {last} over {iterations} iterations"
    print(f"PASS: {iterations} soak iterations in {minutes} minutes on four CPUs; free pages {first} -> {last}.",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--minutes", type=float, default=10)
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.minutes)
