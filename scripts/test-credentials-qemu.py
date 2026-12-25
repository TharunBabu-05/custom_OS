"""Check credentials and the permission matrix (kernel plan task 549).

`POSIXCHK.ELF creds` runs as root. It creates one file per class and
permission (owner, group, other; read, write, execute) and a file readable
only by supplementary group 3000. It then drops its effective IDs to
1000/2000 with group 3000, while the saved UID stays 0. Every open for
read, open for write and spawn must be allowed exactly where the mode
grants it: 27 checks plus the supplementary group. The saved ID must then
restore root. After all three UIDs drop to 1000, neither setresuid,
setuid nor setgroups may regain root.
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
        disk = Path(directory) / "creds.img"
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
                line = guest.check("appterm 60 /boot/POSIXCHK.ELF creds", "PASS: credentials", 60)
                guest.wait("path=/boot/POSIXCHK.ELF state=exited code=0 ", 30)
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    assert "27 permission checks" in line, line
    print(f"PASS: {line.strip()}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
