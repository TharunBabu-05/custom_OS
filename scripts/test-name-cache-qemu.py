"""Measure the VFS name cache on FAT32 lookups (kernel plan task 552).

`PERF.ELF lookup 2000 PATH` stats PATH 2,000 times. Each lookup of a /boot
file without the cache scans the FAT32 directory over USB storage. It runs
with `vfscache off` and then `vfscache on`, for a file that exists and for
one that does not (negative entries). The warm cached run must be at least
three times faster in both cases. The cache's hit count must rise, and a
file created on a writable volume must invalidate it (checked by the host
storage suites through the namespace generation).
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
COUNT = 2000


def lookup(guest, path):
    name = "lookup-floor" if path == "-" else "lookup"
    line = guest.check(f"appterm 60 /boot/PERF.ELF lookup {COUNT} {path}", f"PERF {{\"name\":\"{name}\"", 70)
    guest.wait("App resources restored", 30)
    return int(re.search(r"\"us\":(\d+)", line)[1])


def run(kernel, image):
    results = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "names.img"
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
                lookup(guest, "-")
                floor = lookup(guest, "-")
                for path in ("/boot/SPIN.ELF", "/boot/NOSUCHFILE.ELF"):
                    guest.check("vfscache off", "VFS name cache enabled=no")
                    cold = lookup(guest, path)
                    guest.check("vfscache on", "VFS name cache enabled=yes")
                    lookup(guest, path)
                    warm = lookup(guest, path)
                    results[path] = (cold, warm)
                stats = guest.check("vfscache", "VFS name cache enabled=yes")
            finally:
                process.kill()
                process.wait()
    hits = int(re.search(r"hits=(\d+)", stats)[1])
    assert hits >= 2 * COUNT, stats
    # The lookup is the time above the system call floor (QEMU TCG makes
    # each exception entry and exit expensive).
    for path, (cold, warm) in results.items():
        assert cold - floor >= 3 * max(1, warm - floor), f"{path}: uncached {cold} us, cached {warm} us, floor {floor}"
    summary = "; ".join(f"{path} {cold} us uncached, {warm} us cached ({(cold - floor) / max(1, warm - floor):.1f}x "
                        f"above the floor)" for path, (cold, warm) in results.items())
    print(f"PASS: {COUNT} lookups each, system call floor {floor} us: {summary}; {hits} cache hits.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
