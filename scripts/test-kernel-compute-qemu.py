"""Check preemptible kernel compute jobs (kernel plan task 526) in QEMU.

SECCHK keyring derives a public key and signs with a keyring P-256 key.
Both run as kernel compute jobs while the caller waits inside the kernel:
computeinfo must show the jobs completed and none run inline, and
kernellatency must not show UOS_SYS_KEYCTL blocking the kernel for longer
than BLOCK_LIMIT_US, although the arithmetic itself takes longer.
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
BLOCK_LIMIT_US = 2000


def syscall_id(name):
    match = re.search(rf"\bUOS_SYS_{name}\s*=\s*(\d+)", (ROOT / "include/user_abi.h").read_text())
    return int(match.group(1))


def boot(kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "max", "-smp", "4", "-m",
            "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false", "-device",
            "virtio-rng-device", "-drive", f"file={disk},if=none,format=raw,id=media", "-device",
            "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def compute(guest):
    line = guest.check("computeinfo", "Kernel compute jobs:")
    return {key: int(value) if value.isdigit() else value for key, value in re.findall(r"(\w+)=(\w+)", line)}


def run(kernel, image):
    keyctl = syscall_id("KEYCTL")
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "compute.img"
        shutil.copyfile(image, disk)
        with boot(kernel, disk) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("datainit", "/data: OurOS extents v5")
                before = compute(guest)
                guest.check("kernellatency reset", "atency")
                for _ in range(3):
                    guest.send("appterm 40 /boot/SECCHK.ELF keyring")
                    guest.wait("PASS: security keyring.", 45)
                    guest.wait("App resources restored", 20)
                after = compute(guest)
                jobs = after["completed"] - before["completed"]
                assert jobs >= 6 and after["inline"] == before["inline"] and after["running"] == "no", (before, after)
                guest.send("kernellatency")
                report = guest.wait("Kernel latency v1", 10)
                time.sleep(0.5)
                lines = [report] + [line for line in guest.recent if "slowest source=" in line]
                for line in lines:
                    for source, value in re.findall(r"source=(\w+) max_us=(\d+)", line):
                        if source == f"svc{keyctl}":
                            assert int(value) < BLOCK_LIMIT_US, line
                print(f"PASS: {jobs} keyring P-256 operations ran as {after['steps'] - before['steps']} compute "
                      f"steps while their callers waited; KEYCTL never blocked the kernel for {BLOCK_LIMIT_US} us.",
                      flush=True)
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
