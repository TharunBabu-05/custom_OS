"""Check the signal model additions on AArch64 (kernel plan task 548).

`POSIXCHK.ELF signals` runs a signal conformance sequence. A store to a
read-only page raises SIGSEGV; the handler must get the exact fault
address, make the page writable and return, and the store is retried and
lands. A futex wait interrupted by SIGALRM returns EINTR without
SA_RESTART, and with SA_RESTART it continues until the word changes. SIGCHLD
reaches the parent when a child exits. SIGTSTP stops a spinning child (no
CPU time while stopped) and SIGCONT resumes it. The earlier handler, mask,
alternate stack and suspend checks of POSIXCHK keep running in their own
suites.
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
        disk = Path(directory) / "signals.img"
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
                guest.check("proclimits 6 3", "Process capacity: foreground=6")
                line = guest.check("appterm 30 /boot/POSIXCHK.ELF signals", "PASS: POSIX signals", 40)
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
