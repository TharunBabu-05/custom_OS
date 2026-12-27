"""POSIX threads on four CPUs (task 575).

In the multicore shell, PTHCHK.ELF runs its thread cases (attributes, mutex
types, timed condition waits, read-write try locks, barriers, spin locks,
keys with destructors, pthread_exit, cleanup handlers, deferred
cancellation) and eight threads hammering malloc and stdio, whose printed
lines must all arrive whole. POSIXCHK's thread cases and THRCHK's
64-thread condition-variable stress must still pass.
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


def collect(guest, timeout=180):
    lines = []
    while True:
        line = guest.wait("", timeout).strip()
        lines.append(line)
        if line.startswith("child exit="):
            return lines


def run(kernel, image):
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
            guest.check("proclimits 72 3", "Process capacity: foreground=72")
            guest.check("appsmpshell", "OurOS EL0 shell", 20)
            time.sleep(0.5)
            guest.send("run -t 120 /boot/PTHCHK.ELF")
            pthchk = collect(guest)
            time.sleep(0.5)
            guest.send("run -t 120 /boot/POSIXCHK.ELF threads")
            posix = collect(guest)
            time.sleep(0.5)
            guest.send("run -t 120 /boot/THRCHK.ELF threads 64")
            threads = collect(guest)
            time.sleep(0.5)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    failed = [line for line in pthchk if line.startswith("FAIL")]
    assert not failed and pthchk[-1] == "child exit=0", "\n".join(pthchk)
    passed = next(line for line in pthchk if line.startswith("PASS: pthchk"))
    count = int(re.search(r"pthchk (\d+) thread cases", passed)[1])
    hammer = [line for line in pthchk if "hammer" in line and "thread=" in line]
    whole = [line for line in hammer if re.fullmatch(r"hammer thread=\d step=\d{4} check=[0-9a-f]{8}", line)]
    assert len(hammer) == len(whole) == 8 * 20, (len(hammer), len(whole), [l for l in hammer if l not in whole][:5])
    assert posix[-1] == "child exit=0" and any("PASS" in line for line in posix), posix
    assert threads[-1] == "child exit=0" and any("PASS: threads count=64" in line for line in threads), threads
    print(f"PASS: PTHCHK passed {count} thread cases on four CPUs and its 8-thread malloc and stdio hammer printed "
          f"{len(whole)} whole lines; POSIXCHK threads and THRCHK's 64-thread condition stress still pass.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    args = parser.parse_args()
    run(args.kernel.resolve(), args.image.resolve())


if __name__ == "__main__":
    main()
