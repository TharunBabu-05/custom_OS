"""Hold the boot CPU broker to its table and budget (kernel plan task 531).

The handoff-test kernel boots on four CPUs. In the multicore shell four
`FORKCHK.ELF storm` processes each fork and reap 100 children at once,
then `wc` and `cmp` read boot files and `THRCHK.ELF fdrace` races
descriptors. Afterwards:

- allocated memory, heap objects, kernel stacks, ASIDs and open files
  are back at the baseline taken after a warm-up storm;
- no call the broker's table says it owns ran on a worker CPU
  (`Kernel latency broker ... violations=0`);
- the share of brokered calls is no higher than the budget in
  docs/kernel-broker-budget.json, which may only go down;
- `pageaudit` finds every page frame consistent, no refused free and no
  page still shared (task 532). With --debug-kernel (-DebugMemory) every
  fork also audited all page owners, and none mismatched.
"""

import argparse
import json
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
BUDGET = ROOT / "docs/kernel-broker-budget.json"


class Transcript:
    """Keeps every console line; finished programs can share one."""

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


def exact(guest, marker, seconds=180):
    end = time.monotonic() + seconds
    while guest.wait(marker, max(1, end - time.monotonic())).strip() != marker:
        pass


def baseline(guest):
    guest.send("meminfo")
    allocated = guest.wait("Allocated:").split()[1]
    guest.send("heapinfo")
    objects = int(re.search(r"objects=(\d+)", guest.wait("objects=")).group(1))
    stacks = values(guest.check("kstackinfo", "Kernel stacks:"))
    asids = values(guest.check("asidinfo", "EL0 ASIDs"))
    files = guest.check("fileinfo", "Open files: ").split("Open files: ")[1].split("/")[0]
    return {"allocated": allocated, "heap_objects": objects, "live_stacks": stacks["live"],
            "asids_in_use": asids["in_use"], "open_files": int(files)}


STORM_PASS = "PASS: fork storm reaped 100 children with their exit codes."


def storms(guest, log, count, scale=1):
    # Only type into an idle shell: keys sent while a foreground program
    # owns the terminal can be lost. The -DataRaces kernel calls its detector
    # on every access, so its budgets are scaled.
    for _ in range(count):
        guest.send(f"bg {min(120 * scale, 300)} /boot/FORKCHK.ELF storm")
        guest.wait("job pid=", 30)
        time.sleep(0.3)
    guest.send("waitall")
    end = time.monotonic() + 240 * scale
    # Background jobs and the shell share the console, so a storm's PASS
    # line can land anywhere inside a job's "job pid=N exit=C" ("job
    # pid=PASS: ..." then "N exit=C", or "job pid=N exit=PASS: ..." then
    # "C"). Take those sentences out of the stream and count whole lines.
    def finished():
        text = "\n".join(log.lines).replace(STORM_PASS + "\n", "")
        return len(re.findall(r"job pid=\d+ exit=-?\d+", text))

    while finished() < count:
        if time.monotonic() > end:
            raise RuntimeError(f"{finished()} of {count} storms finished:\n" + "\n".join(log.lines[-20:]))
        try:
            guest.wait("", min(5, max(1, end - time.monotonic())))
        except RuntimeError:
            pass
    time.sleep(0.5)
    passed = sum(line.count(STORM_PASS) for line in log.lines)
    failed = [line for line in log.lines if "FAIL" in line]
    assert passed >= count and not failed, (passed, failed, log.lines[-20:])
    log.lines.clear()


def page_audit(guest, log, debug):
    mark = len(log.lines)
    guest.check("pageaudit", "page owners checked=")
    report = log.lines[mark:]
    assert any("PASS: PMM buddy/bitmap accounting." in line for line in report), report
    frames = values(next(line for line in report if line.startswith("Page frames")))
    owners = values(next(line for line in report if "page owners checked=" in line))
    assert frames["bad_frees"] == 0 and frames["shared"] == 0, frames
    assert owners["mismatched"] == 0 and owners["fork_faults"] == 0, owners
    if debug:
        assert owners["fork_audits"] >= 400 and owners["fork_pages"] >= 10 * owners["fork_audits"], owners
        reports = [line for line in log.lines if "PAGEAUDIT:" in line or "KASAN-lite: poisoned" in line]
        assert not reports, reports
    return frames, owners


def run(kernel, image, debug, check_races=False):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "broker.img"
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
                guest.check("proclimits 16 3", "Process capacity: foreground=16 services=3")
                guest.check("appsmpshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                scale = 4 if check_races else 1
                storms(guest, log, 1, scale)  # warm the block cache and shared ELF pages
                guest.send("exit")
                guest.wait("App resources restored", 60)
                before = baseline(guest)
                guest.check("kernellatency reset", "Kernel latency counters reset.")
                guest.check("appsmpshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                storms(guest, log, 4, scale)
                guest.send("wc /boot/SHELL.ELF && cmp /boot/SHELL.ELF /boot/SHELL.ELF && echo read-done")
                exact(guest, "read-done")
                guest.send("/boot/THRCHK.ELF fdrace")
                guest.wait("PASS: fdrace four threads", 120 * scale)
                guest.wait("child exit=0", 30)
                time.sleep(0.5)
                guest.send("exit")
                guest.wait("App resources restored", 60)
                after = baseline(guest)
                assert after == before, (before, after)
                frames, owners = page_audit(guest, log, debug)
                mark = len(log.lines)
                guest.check("kernellatency", "Kernel latency broker owns=")
                guest.check("fileinfo", "Open files: ")
                report = log.lines[mark:]
                calls = values(next(line for line in report if "Kernel latency slice calls" in line))
                table = values(next(line for line in report if "Kernel latency broker owns=" in line))
                assert table["violations"] == 0, next(line for line in report if "broker owns=" in line)
                budget = json.loads(BUDGET.read_text())
                share = calls["brokered_permille"]
                assert calls["local"] + calls["brokered"] > 1000, calls
                # The budget is for the release-shaped kernel; -DebugMemory timing differs.
                assert debug or share <= budget["max_brokered_permille"], (calls, budget)
                races = None
                if check_races:  # -DataRaces kernel (task 566)
                    reports = [line for line in log.lines if line.startswith("KCSAN: data race")]
                    races = values(guest.check("kcsaninfo", "KCSAN watchpoints="))
                    assert not reports and races["races"] == 0 and races["samples"] > 1000, (reports, races)
                print(f"PASS: four fork storms of 100 children on four CPUs left memory {after['allocated']}, "
                      f"{after['heap_objects']} heap objects, {after['asids_in_use']} ASIDs and "
                      f"{after['open_files']} open files at the baseline; the broker owns {table['owns']} call "
                      f"numbers with no violation, and {share} per mille of {calls['local'] + calls['brokered']} "
                      f"slice calls were brokered (budget {budget['max_brokered_permille']}); page frames "
                      f"consistent with {frames['user']} user and {frames['table']} table pages and no refused "
                      f"free" + (f", {owners['fork_audits']} fork-time owner audits of {owners['fork_pages']} pages clean" if debug else "")
                      + (f", no data race in {races['samples']} watched samples" if races else "") + ".",
                      flush=True)
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path)
    parser.add_argument("--debug-kernel", action="store_true", help="-DebugMemory kernel: check fork-time audits")
    parser.add_argument("--check-races", action="store_true", help="-DataRaces kernel: require no data race")
    options = parser.parse_args()
    default = ("build/debug-races/handoff-test/kernel.bin" if options.check_races
               else "build/debug-memory/handoff-test/kernel.bin" if options.debug_kernel else "build/handoff-test/kernel.bin")
    run((options.kernel or ROOT / default).resolve(), options.image.resolve(), options.debug_kernel or options.check_races,
        options.check_races)
