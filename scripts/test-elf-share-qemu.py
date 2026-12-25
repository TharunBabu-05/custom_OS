"""Share program text between eight instances in QEMU (kernel plan task 540).

`appmulti -t 3 -n 8 /boot/SPIN.ELF` runs eight copies of one program at
once. Their read-only and executable ELF pages must come from the shared
table (now 256 pages instead of 32): `elfshare` must report pages saved
for at least seven extra instances and no private fallback copies.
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


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "elf.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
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
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
                before = guest.check("elfshare", "ELF shared pages")
                guest.check("proclimits 16 3", "Process capacity: foreground=16")
                guest.send("appmulti -t 3 -n 8 /boot/SPIN.ELF")
                guest.wait("App resources restored", 60)
                after = guest.check("elfshare", "ELF shared pages")
            finally:
                process.kill()
                process.wait()
    old = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", before)}
    new = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", after)}
    assert new["limit"] == 256 and new["peak_saved"] >= 7, new
    assert new["private_fallbacks"] == old["private_fallbacks"], (old, new)
    print(f"PASS: eight instances shared their ELF pages: peak {new['peak_saved']} pages saved, no private "
          "fallback copy.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
