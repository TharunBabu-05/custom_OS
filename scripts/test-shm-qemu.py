"""Shared memory between processes (task 578).

In the multicore shell, SHMCHK.ELF checks named objects (shm_open, sizes,
O_EXCL, bad names, two mappings of one object, EBUSY on shrinking a mapped
object, private copy-on-write mappings, read-only descriptors, unlink while
mapped, a fault past the object's size), memfd_create and MAP_SHARED
anonymous memory across fork, a process-shared condition variable, and
robust mutexes whose owning process dies with and without a waiter. Then a
child streams 1 GiB through a 1 MiB ring in a shared object to its parent,
which checks every word; the data path makes only futex calls.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]


def collect(guest, timeout=320):
    lines = []
    while True:
        line = guest.wait("", timeout).strip()
        lines.append(line)
        if line.startswith("child exit="):
            return lines


def run(kernel, image, mib):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive",
            f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("smpstart", "Secondary CPUs online=3", 30)
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.check("appsmpshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            guest.send("run -t 120 /boot/SHMCHK.ELF")
            cases = collect(guest)
            time.sleep(0.5)
            guest.send(f"run -t 300 /boot/SHMCHK.ELF ring {mib}")
            ring = collect(guest)
            time.sleep(0.5)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    failed = [line for line in cases if line.startswith("FAIL")]
    assert not failed and cases[-1] == "child exit=0", "\n".join(cases)
    count = int(re.search(r"PASS: shmchk (\d+) shared memory cases", "\n".join(cases))[1])
    stats = re.search(r"ring bytes=(\d+) ms=(\d+) mib_per_s=(\d+) consumer_futex_calls=(\d+) "
                      r"producer_futex_calls=(\d+)", "\n".join(ring))
    assert stats and ring[-1] == "child exit=0" and any(l.startswith("PASS: shmchk ring") for l in ring), ring
    assert int(stats[1]) == mib << 20, stats[0]
    calls = int(stats[4]) + int(stats[5])
    print(f"PASS: SHMCHK passed {count} cases (named, memfd and shared anonymous objects, bounds, private copies, a "
          f"shared condition variable, robust mutexes with and without a waiter); a child passed {mib} MiB through a "
          f"1 MiB shared ring in {int(stats[2])} ms ({stats[3]} MiB/s) with {calls} futex calls and no data "
          f"copied by the kernel.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--mib", type=int, default=1024)
    args = parser.parse_args()
    run(args.kernel.resolve(), args.image.resolve(), args.mib)


if __name__ == "__main__":
    main()
