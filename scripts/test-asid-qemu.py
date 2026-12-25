"""Run more than 255 address spaces at once with 16-bit ASIDs (kernel plan task 541).

The handoff-test kernel (built with -Asid16 auto, so TCR_EL1.AS is set on
QEMU's Cortex-A76, which reports 16-bit ASIDs) raises the foreground
process limit and runs `FORKCHK.ELF wide`: 300 children stay live at once,
blocked on a pipe, then exit. `asidinfo` must report 16-bit ASIDs, at
least 300 assignments and no eviction, so no ASID was taken from a live
address space and no full TLB flush was needed.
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
        disk = Path(directory) / "asid.img"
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
                guest.check("proclimits 320 3", "Process capacity: foreground=320 services=3")
                guest.check("appterm 600 /boot/FORKCHK.ELF wide", "PASS: 300 children were live at once", 620)
                guest.wait("App resources restored", 60)
                info = guest.check("asidinfo", "EL0 ASIDs bits=")
            finally:
                process.kill()
                process.wait()
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", info)}
    assert fields["bits"] == 16 and fields["assignments"] >= 300 and fields.get("evictions", 0) == 0, info
    print(f"PASS: 300 live address spaces used {fields['assignments']} 16-bit ASID assignments with no eviction "
          "and no full TLB flush.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
