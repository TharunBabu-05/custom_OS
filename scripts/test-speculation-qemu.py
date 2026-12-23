"""Check the Spectre-class mitigation state reported by the AArch64 kernel in QEMU.

Cortex-A76 (Pi 5 core): BHB loop of 24 on every EL0 exception, DSSBS=0, and
EL0 programs, faults and four-CPU syscalls still work with the loop active.
Cortex-A53 (Pi Zero 2 W core): not affected by BHB, so no loop.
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


def boot(cpu, kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", cpu,
            "-smp", "4", "-m", "256", "-display", "none", "-monitor", "none", "-net", "none",
            "-serial", "stdio", "-kernel", str(kernel), "-append", "ouros.startup=monitor",
            "-device", "qemu-xhci,id=xhci,p3=0", "-drive", f"file={disk},if=none,format=raw,id=fixture",
            "-device", "usb-storage,bus=xhci.0,drive=fixture"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def report(guest):
    line = guest.check("speculation", "Speculation: midr=")
    fields = dict(re.findall(r"(\w+)=(\S+)", line))
    print(line)
    return fields


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "speculation.img"
        shutil.copyfile(image, disk)
        with boot("cortex-a76", kernel, disk) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                fields = report(guest)
                assert fields["bhb_loop"] == "24", fields
                assert fields["dssbs"] == "0", fields
                assert fields["v3"] == "not-affected", fields
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.send("appterm 5 /boot/HELLO.ELF")
                guest.wait("Hello from an OurOS EL0 application.")
                guest.wait("App resources restored; monitor ready.")
                guest.send("appterm 5 /boot/FAULT.ELF")
                guest.wait("path=/boot/FAULT.ELF state=faulted code=125")
                guest.wait("App resources restored; monitor ready.")
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
                ids = re.findall(r"\bUOS_SYS_\w+\s*=\s*\d+", (ROOT / "include/user_abi.h").read_text())
                passes = f"PASS: SVCFUZZ covered {len(ids)} syscall IDs"
                guest.send("appmulti -t 15 " + " ".join(["/boot/SVCFUZZ.ELF"] * 4))
                for _ in range(4):
                    guest.wait(passes, 24)
                guest.wait("App resources restored")
                guest.check("smpirq off", "Secondary SGI routes released")
                guest.check("smpstop", "Secondary CPU stacks released")
                print("PASS: Cortex-A76 BHB loop=24 and DSSBS=0; EL0 programs, faults and four-CPU syscalls work.")
            finally:
                process.kill()
                process.wait()
        with boot("cortex-a53", kernel, disk) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                fields = report(guest)
                assert fields["bhb_loop"] == "0", fields
                assert fields["dssbs"] == "0", fields
                print("PASS: Cortex-A53 is not BHB-affected; no loop.")
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
