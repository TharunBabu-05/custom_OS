"""Measure the VFS name cache on FAT32, RAMFS and OurFS v7 lookups.

The FAT32 cases run 2,000 stat calls; the deep RAMFS and V7 paths run 10,000.
Each existing and absent path is measured with `vfscache off` and `on`.
The warm cached lookup time above the syscall floor must improve at least
threefold. Host filesystem tests cover namespace and permission invalidation.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
COUNT = 2000
DEEP_COUNT = 10000


def lookup(guest, path, count):
    name = "lookup-floor" if path == "-" else "lookup"
    line = guest.check(f"appterm 180 /boot/PERF.ELF lookup {count} {path}", f"PERF {{\"name\":\"{name}\"", 190)
    guest.wait("App resources restored", 30)
    return int(re.search(r"\"us\":(\d+)", line)[1])


def shell_check(guest, command):
    guest.send(f"{command} && echo names-ok")
    deadline = time.monotonic() + 30
    while guest.wait("names-ok", max(1, deadline - time.monotonic())).strip() != "names-ok":
        if time.monotonic() > deadline:
            raise RuntimeError(f"Name cache fixture command failed: {command}")


def run(kernel, image):
    results = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "names.img"
        subprocess.run([sys.executable, str(ROOT / "scripts/mkfs-v7.py"), str(image), str(disk)], check=True)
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
                guest.check("datainit", "/data: OurFS v7")
                guest.check("datawrite on", "OurFS v7 writable")
                guest.check("appshell", "OurOS EL0 shell")
                # A deep path exercises ancestor traversal and directory scans.
                paths = {}
                for root in ("/tmp", "/data"):
                    deep = root
                    components = ("cache", *"abcdefghijkl") if root == "/tmp" else ("cache", "one", "two", "three", "four", "five")
                    for name in components:
                        deep += "/" + name
                        shell_check(guest, f"mkdir {deep}")
                    shell_check(guest, f"write {deep}/file sample")
                    paths[root] = deep
                guest.send("exit")
                guest.wait("App resources restored", 30)
                floors = {}
                for count in (COUNT, DEEP_COUNT):
                    lookup(guest, "-", count)
                    floors[count] = lookup(guest, "-", count)
                for path in ("/boot/SPIN.ELF", "/boot/NOSUCHFILE.ELF", *(f"{deep}/{name}" for deep in paths.values()
                                                                      for name in ("file", "missing"))):
                    count = COUNT if path.startswith("/boot/") else DEEP_COUNT
                    floor = floors[count]
                    guest.check("vfscache off", "VFS name cache enabled=no")
                    cold = lookup(guest, path, count)
                    guest.check("vfscache on", "VFS name cache enabled=yes")
                    lookup(guest, path, count)
                    warm = lookup(guest, path, count)
                    results[path] = (cold, warm, floor, count)
                    print(f"{path}: uncached {cold} us, cached {warm} us, floor {floor} us", flush=True)
                stats = guest.check("vfscache", "VFS name cache enabled=yes")
            finally:
                process.kill()
                process.wait()
    hits = int(re.search(r"hits=(\d+)", stats)[1])
    assert hits >= 2 * COUNT, stats
    # The lookup is the time above the system call floor (QEMU TCG makes
    # each exception entry and exit expensive).
    for path, (cold, warm, floor, count) in results.items():
        assert cold - floor >= 3 * max(1, warm - floor), f"{path}: uncached {cold} us, cached {warm} us, floor {floor}"
    summary = "; ".join(f"{path} {count} lookups: {cold} us uncached, {warm} us cached "
                        f"({(cold - floor) / max(1, warm - floor):.1f}x above the {floor} us floor)"
                        for path, (cold, warm, floor, count) in results.items())
    print(f"PASS: {summary}; {hits} cache hits.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
