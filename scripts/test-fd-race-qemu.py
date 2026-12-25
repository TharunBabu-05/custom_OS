"""Race threads over shared descriptor tables on four CPUs (kernel plan task 529).

Two `THRCHK.ELF fdrace` processes run at once in the multicore shell, four
threads each. Every thread dup2s files into its own slot, reads, writes and
seeks there, and closes its neighbour's slot, so closes land while other
CPUs read. Worker CPUs answer close and dup2 themselves; a file whose last
slot was closed is released at the round boundary. Each read must return
whole data or EBADF, both processes must pass, and no file may stay open.
With --check-locks (the -DebugMemory kernel) the lock checker and
KASAN-lite must stay silent.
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
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=media",
            "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def race_check(guest, log):
    """-DataRaces kernel (task 566): the workload must report no data race."""
    reports = [line for line in log.lines if line.startswith("KCSAN: data race")]
    status = values(guest.check("kcsaninfo", "KCSAN watchpoints="))
    assert not reports and status["races"] == 0 and status["samples"] > 1000, (reports, status)
    return status


def run(kernel, image, check_locks, check_races=False):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "fd-race.img"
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
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
                # The shell and two processes of four threads need nine of
                # the default eight foreground task slots.
                guest.check("proclimits 16 3", "Process capacity: foreground=16 services=3")
                before = guest.check("fileinfo", "Open files: ")
                guest.check("appsmpshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                guest.send("bg 60 /boot/THRCHK.ELF fdrace")
                time.sleep(0.3)
                guest.send("/boot/THRCHK.ELF fdrace")
                results = [values(guest.wait("PASS: fdrace four threads", 120)) for _ in range(2)]
                time.sleep(1)
                guest.send("exit")
                summary = values(guest.wait("fd_local_closes=", 60))
                guest.wait("App resources restored", 60)
                after = guest.check("fileinfo", "Open files: ")
                failures = [line for line in log.lines if "FAIL: THRCHK" in line]
                assert not failures, failures
                assert before.split("Open files: ")[1].startswith("0/"), before
                assert after.split("Open files: ")[1].startswith("0/"), after
                for result in results:
                    assert result["read"] > 0 and result["closes"] == 800 and result["opens"] == 400, result
                assert summary["fd_local_closes"] >= 800 and summary["fd_local_dups"] >= 2000, summary
                assert summary["fd_deferred_releases"] >= 400, summary
                if check_locks:
                    reports = [line for line in log.lines if "LOCKDEP:" in line or "KASAN-lite: poisoned" in line]
                    assert not reports, reports
                    status = values(guest.check("lockdep", "Lock dependency cycles="))
                    assert status["cycles"] == 0 and status["sleeps"] == 0 and status["irq"] == 0, status
                races = race_check(guest, log) if check_races else None
                refused = sum(result["refused"] for result in results)
                print(f"PASS: 8 threads on 4 CPUs raced close, dup2, read and write: worker CPUs closed "
                      f"{summary['fd_local_closes']} and dup2ed {summary['fd_local_dups']} descriptors, "
                      f"{summary['fd_deferred_releases']} files were released at round boundaries, {refused} "
                      "reads of a closed slot failed with EBADF and none saw partial data; no file stayed open"
                      + (", with no lock or KASAN report" if check_locks else "")
                      + (f", and no data race in {races['samples']} watched samples" if races else "") + ".",
                      flush=True)
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--check-locks", action="store_true")
    parser.add_argument("--check-races", action="store_true", help="-DataRaces kernel: require no data race")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.check_locks or options.check_races,
        options.check_races)
