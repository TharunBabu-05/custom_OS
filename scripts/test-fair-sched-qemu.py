"""Check the fair and real-time scheduling classes on one CPU (kernel plan task 542).

`SCHEDCHK.ELF fair` runs three CPU-bound children with weights 1, 2 and 4
for 10 s, and each one's share must be within 5 % of its weight. `SCHEDCHK.ELF
realtime` shows that a real-time child runs before the fair class. The
`SCHEDCHK.ELF pi` checks real-time priority inheritance through a PI mutex
(task 546). The default SCHEDCHK run keeps the older weighted, ownership and inheritance
checks passing under the new pick order.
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
        disk = Path(directory) / "fair.img"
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
                guest.check("proclimits 8 3", "Process capacity: foreground=8 services=3")
                shares = guest.check("appterm 60 /boot/SCHEDCHK.ELF fair", "Fair shares permille", 40)
                guest.wait("PASS: fair class shares one CPU by weight", 20)
                guest.wait("App resources restored", 30)
                burn = guest.check("appterm 30 /boot/SCHEDCHK.ELF realtime", "Real-time burn", 20)
                guest.wait("PASS: real-time class runs before the fair class.", 20)
                guest.wait("App resources restored", 30)
                inversion = guest.check("appterm 30 /boot/SCHEDCHK.ELF pi", "PI inversion", 20)
                guest.wait("PASS: real-time priority inheritance", 20)
                guest.wait("App resources restored", 30)
                guest.check("appterm 30 /boot/SCHEDCHK.ELF", "PASS: weighted EL0 scheduling", 30)
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    print(f"PASS: {shares.strip()}; {burn.strip()}; {inversion.strip()}; the weighted, ownership and inheritance checks still pass.",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
