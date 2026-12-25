"""Back large anonymous mappings with transparent 2 MiB blocks (tasks 541 and 567).

`PERF.ELF fill 64` maps 64 MiB of private anonymous memory, touches every
page, checks the pattern and unmaps it in 1 MiB pieces. It runs once with
`thp off` and once with `thp on`. With the policy on, the 2 MiB-aligned
mapping must be backed by at least 31 blocks (one fault and no L3 table per
2 MiB instead of 512 faults and a table). Each block must split back into
pages when its first 1 MiB is unmapped, with the data intact. Both runs must
restore the app's resources, and the page audit must find no bad frame.

Task 567 turned the policy on by default. The boot must report enabled=yes,
and `PERF.ELF collapse 16` faults 16 MiB in 4 KiB pages (read-only first),
makes it read-write, fills it and sleeps: the idle pass must collapse at
least 7 of its 2 MiB slots into blocks with the data intact.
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
FILL_MIB = 64
COLLAPSE_MIB = 16
# 541 measured 11x; on this host both the old and new kernels range 8-10x.
SPEEDUP_FLOOR = 6


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def fill(guest):
    line = guest.check(f"appterm 120 /boot/PERF.ELF fill {FILL_MIB}", "PERF {\"name\":\"fill\"", 130)
    guest.wait("App resources restored", 60)
    return int(re.search(r"\"us\":(\d+)", line)[1])


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "thp.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        booted = time.monotonic()
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                boot_ms = (time.monotonic() - booted) * 1000
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                default = guest.check("thp", "Transparent 2 MiB blocks")
                off = values(guest.check("thp off", "Transparent 2 MiB blocks enabled=no"))
                small_us = fill(guest)
                unchanged = values(guest.check("thp", "Transparent 2 MiB blocks"))
                guest.check("thp on", "Transparent 2 MiB blocks enabled=yes")
                large_us = fill(guest)
                on = values(guest.check("thp", "Transparent 2 MiB blocks"))
                guest.check(f"appterm 60 /boot/PERF.ELF collapse {COLLAPSE_MIB}", "PERF {\"name\":\"collapse\"", 70)
                guest.wait("App resources restored", 60)
                collapsed = values(guest.check("thp", "Transparent 2 MiB blocks"))
                guest.check("thp off", "enabled=no")
                audit = guest.check("pageaudit", "page owners checked=")
            finally:
                process.kill()
                process.wait()
    assert " enabled=yes " in default and " collapses=" in default, default
    assert unchanged["blocks"] == off["blocks"] and unchanged["splits"] == off["splits"], (off, unchanged)
    blocks, splits = on["blocks"] - off["blocks"], on["splits"] - off["splits"]
    assert blocks >= FILL_MIB // 2 - 1, on
    assert splits == blocks, on
    collapses = collapsed["collapses"] - on["collapses"]
    assert collapses >= COLLAPSE_MIB // 2 - 1, (on, collapsed)
    assert large_us * SPEEDUP_FLOOR <= small_us, (large_us, small_us)
    metric = DIAG["record_metric"]  # task 621
    metric("thp.fill_blocks_us", large_us, "us", "lower")
    metric("thp.fill_pages_us", small_us, "us", "lower")
    metric("thp.fill_speedup", small_us / large_us, "x", "higher")
    metric("boot.monitor_ready_ms", boot_ms, "ms", "lower")
    assert "PASS: page owners checked=" in audit and " mismatched=0" in audit, audit
    print(f"PASS: {FILL_MIB} MiB fill used {blocks} transparent 2 MiB blocks and split each one on a 1 MiB munmap; "
          f"fill took {large_us} us with blocks against {small_us} us with 4 KiB pages; the idle pass collapsed "
          f"{collapses} slots of a {COLLAPSE_MIB} MiB region faulted in 4 KiB pages.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
