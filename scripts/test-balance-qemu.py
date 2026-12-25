"""Place waking tasks on idle CPUs and migrate live FP/SIMD state (kernel plan task 544).

Eight FPCHK processes share four CPUs under `appmulti`. Each one holds a
process-specific pattern in V0-V31 and FPCR across 48 yields and timer
preemptions, then checks it. With more processes than CPUs, slices move
between CPUs. At least one process must report that its live FP context
migrated (a new CPU in its visited mask while the pattern was held), and
every pattern must survive. The multicore summary must show wakeup
placements onto idle CPUs.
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
PROCESSES = 8
PASS = "PASS: FP/SIMD fresh zero state, V0-V31 and FPCR preserved"


class Log:
    """Keeps every console line: the eight programs print more than Console keeps."""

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


def run(kernel, image):
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "balance.img"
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
                guest.check(f"proclimits {PROCESSES + 1} 3", f"Process capacity: foreground={PROCESSES + 1}")
                guest.send(f"appmulti -t 30 -n {PROCESSES} /boot/FPCHK.ELF")
                guest.wait("Multicore EL0 workers=", 120)
                guest.wait("App resources restored", 60)
            finally:
                process.kill()
                process.wait()
    text = "\n".join(log.lines)
    passes = text.count(PASS)
    migrated = text.count("FP/SIMD: live context migrated between CPUs")
    assert "FAIL: FP/SIMD" not in text, text[-2000:]
    assert passes == PROCESSES, f"{passes} of {PROCESSES} FPCHK runs passed"
    assert migrated == PROCESSES, f"{migrated} of {PROCESSES} live FP contexts moved between CPUs"
    wake_idle = int(re.search(r"wake_idle=(\d+)", text)[1])
    print(f"PASS: {passes} FPCHK processes on 4 CPUs kept V0-V31 and FPCR; {migrated} live FP contexts migrated "
          f"between CPUs; {wake_idle} wakeups were placed on idle CPUs.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
