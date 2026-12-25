"""Audit every live user page table for kernel leaks and W^X (kernel plan task 537).

The handoff-test kernel starts a spinning service, so at least one user
address space is live, then runs `vmaudit`. The audit walks each live TTBR0
root: every page reachable from EL0 must lie inside the user range, and no
EL0 page may be writable and executable at once. The command must print
PASS with at least one address space and some EL0 pages, and no page
outside the range or writable and executable. With --debug-kernel the
-DebugMemory kernel also audits after every fork, so FORKCHK's children are
counted as well (FORKCHK storm forks 100 children).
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


def run(kernel, image, forks):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "vmaudit.img"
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
                guest.check("svc start -n spinner -r 0 /boot/SPIN.ELF", "Service started")
                if forks:
                    guest.check("appterm 120 /boot/FORKCHK.ELF storm", "PASS: fork storm reaped 100 children", 140)
                    guest.wait("App resources restored", 60)
                report = guest.check("vmaudit", "vmaudit audits=")
                guest.check("svc stop spinner", "active=no")
            finally:
                process.kill()
                process.wait()
    assert "PASS: vmaudit" in report, report
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", report)}
    assert fields["spaces"] >= 1 and fields["el0_pages"] > 0, report
    assert fields["el0_outside"] == 0 and fields["el0_wx"] == 0, report
    if forks:
        assert fields["audits"] > 1, report
    print(f"PASS: vmaudit walked {fields['spaces']} address spaces in {fields['audits']} audits: "
          f"{fields['el0_pages']} EL0 pages, none outside the user range, none writable and executable.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--debug-kernel", action="store_true", help="the kernel audits after every fork (-DebugMemory)")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.debug_kernel)
