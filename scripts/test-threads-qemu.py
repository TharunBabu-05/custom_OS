"""Run 64 threads in one process on four CPUs (kernel plan task 547).

The three-thread limit is now 64 per process, plus the foreground slots and
the process page budget. In the multicore shell on a four-CPU guest,
`THRCHK.ELF threads 64` starts 64 threads from a futex barrier. Each one
runs 200 rounds of a sleeping mutex around a shared counter, an atomic
increment, and a condition-word handoff with its partner thread (futex wait
and wake). Every count must come out exact. The default THRCHK run (shared
threads, guarded stacks, join, revocation) must still pass.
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
THREADS = 64


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "threads.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("smpstart", "Secondary CPUs online=3", 30)
                guest.check("smpirq on", "Secondary SGI routes ready")
                # The shell, THRCHK and 64 threads.
                guest.check(f"proclimits {THREADS + 8} 3", f"Process capacity: foreground={THREADS + 8}")
                guest.check("appsmpshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                guest.send(f"/boot/THRCHK.ELF threads {THREADS}")
                stress = guest.wait("PASS: threads count=", 240)
                time.sleep(0.5)
                guest.send("/boot/THRCHK.ELF")
                guest.wait("PASS: shared threads, guarded stacks", 60)
                time.sleep(0.5)
                guest.send("exit")
                guest.wait("App resources restored", 60)
            finally:
                process.kill()
                process.wait()
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", stress)}
    assert fields["count"] == THREADS and fields["mutex_increments"] == THREADS * 200, stress
    print(f"PASS: {THREADS} threads in one process on four CPUs: {fields['mutex_increments']} mutex increments, "
          f"{fields['condition_handoffs']} condition handoffs, {fields['futex_waits']} futex waits; the default "
          "thread checks still pass.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
