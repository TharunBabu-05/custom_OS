"""Check the lock validator (kernel plan task 527) in QEMU.

On the -DebugMemory handoff-test kernel every smp_lock has a class and
every acquisition is checked. A workload of threads, futex mutexes, kernel
waits, keyring signing and four-CPU system calls must leave no LOCKDEP
report and no recorded inversion, sleep or IRQ-context acquisition. Then a
seeded inversion, a seeded sleep with a lock held and a seeded lock in an
IRQ handler must each be reported with their call sites.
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


class Transcript:
    """Keeps every console line for the final checks."""

    def __init__(self):
        self.lines = []

    def capture(self, stream, emit):
        for line in stream:
            self.lines.append(line.decode(errors="replace").rstrip())
            emit(line)

    def assertion(self, marker):
        pass

    def missing(self, eof):
        pass

    def command(self, command):
        pass


def boot(kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "max", "-smp", "4", "-m",
            "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false", "-device",
            "virtio-rng-device", "-drive", f"file={disk},if=none,format=raw,id=media", "-device",
            "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def app(guest, command, marker, seconds=40):
    guest.send(f"appterm {seconds} /boot/{command}")
    guest.wait(marker, seconds + 5)
    guest.wait("App resources restored", 30)


def status(guest):
    line = guest.check("lockdep", "Lock dependency cycles=")
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "lockdep.img"
        shutil.copyfile(image, disk)
        log = Transcript()
        with boot(kernel, disk) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("datainit", "/data: OurOS extents v5")
                app(guest, "THRCHK.ELF churn 50", "PASS: thread create and exit cycles=50")
                app(guest, "THRCHK.ELF mutexes", "PASS: contended mutex sleeps and wakes")
                app(guest, "THRCHK.ELF sleep", "PASS: two threads slept 40 times")
                app(guest, "SECCHK.ELF keyring", "PASS: security keyring.")
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
                ids = re.findall(r"\bUOS_SYS_\w+\s*=\s*\d+", (ROOT / "include/user_abi.h").read_text())
                guest.send("appmulti -t 20 " + " ".join(["/boot/SVCFUZZ.ELF"] * 4))
                for _ in range(4):
                    guest.wait(f"PASS: SVCFUZZ covered {len(ids)} syscall IDs", 40)
                guest.wait("App resources restored")
                guest.check("smpirq off", "Secondary SGI routes released")
                guest.check("smpstop", "Secondary CPU stacks released")
                clean = status(guest)
                reports = [line for line in log.lines if "LOCKDEP:" in line]
                assert not reports, reports
                assert clean["cycles"] == 0 and clean["sleeps"] == 0 and clean["irq"] == 0, clean
                assert clean["overflows"] == 0 and clean["unchecked"] == 0 and clean["classes"] > 8, clean
                print(f"PASS: the workload took {clean['classes'] - 8} dynamically classed locks plus the named "
                      "classes with no inversion, sleep or IRQ-context report.", flush=True)
                seeded = len(log.lines)
                guest.check("lockdepcheck", "PASS: lock dependency cycle detected.")
                guest.check("lockdepcheck sleep", "PASS: sleep with a lock held reported.")
                guest.check("lockdepcheck irq", "PASS: lock in an IRQ handler reported.")
                text = "\n".join(log.lines[seeded:])
                assert re.search(r"LOCKDEP: order inversion: test A taken at 0x[0-9a-f]+ while holding test B "
                                 r"\(taken at 0x[0-9a-f]+\); the first order test A -> test B was set at 0x", text), text
                assert re.search(r"LOCKDEP: sleep at 0x[0-9a-f]+ while holding test A taken at 0x", text), text
                assert re.search(r"LOCKDEP: test A taken in an IRQ handler at 0x", text), text
                after = status(guest)
                assert after["cycles"] == 0 and after["sleeps"] == 0 and after["irq"] == 0, after
                print("PASS: seeded inversion, sleep and IRQ-context acquisitions were each reported with their "
                      "call sites.", flush=True)
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/debug-memory/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
