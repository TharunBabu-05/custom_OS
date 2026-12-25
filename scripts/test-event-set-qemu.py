"""Check event sets: one readiness API over many sources (kernel plan task 550).

`POSIXCHK.ELF events` creates an event set and watches eight timers (level),
a pipe read end (edge), a forked child's exit (one-shot) and a pending
signal (level) in one loop. Timers must report in the order they were
armed. The pipe edge must report once although its byte stays unread.
The child exit must report once and the signal once. After the loop the
pipe entry switches to level and must report on every wait, a regular
file must report as readable, and a closed set must give EBADF.
"""

import argparse
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "events.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("proclimits 4 3", "Process capacity: foreground=4")
                line = guest.check("appterm 60 /boot/POSIXCHK.ELF events", "PASS: event set", 40)
                guest.wait("path=/boot/POSIXCHK.ELF state=exited code=0 ", 30)
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    print(f"PASS: {line.strip()}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
