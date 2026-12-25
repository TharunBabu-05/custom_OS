"""Check per-process resource limits and CPU time (kernel plan task 551).

`POSIXCHK.ELF limits` sets each limit and checks its documented error:
NOFILE gives ENOSPC at the limit, AS gives ENOMEM for a mapping past it,
NPROC gives EAGAIN for a second live child, STACK makes a 48 KiB recursion
that finishes without a limit fault under a 32 KiB one, and CPU stops a
spinning child with code 152 after 300 ms of CPU time. A child that drops
root may lower a limit but not raise it. Last, the user plus system CPU
time of a one-second busy loop must match its wall time within 2 %.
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
        disk = Path(directory) / "limits.img"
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
                guest.check("proclimits 5 3", "Process capacity: foreground=5")
                line = guest.check("appterm 60 /boot/POSIXCHK.ELF limits", "PASS: limits", 60)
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
