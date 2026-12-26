"""SMP soak: repeat mixed kernel workloads on four or eight CPUs for a set time (tasks 561, 619, 585).

Each iteration runs FPCHK processes across all CPUs (live FP/SIMD
migration), ten offline and online cycles of one CPU, a 100-child fork
storm, the page owner audit and vmaudit. Any FAIL line, missing marker,
contained-fault report or lockup report (task 585) stops the soak. Free pages are compared between the
first and the last iteration, and a least-squares trend over all
iterations must not fall faster than the leak budget, so a slow leak fails
it too. --report writes the per-iteration samples and the trend as
Markdown.

    python scripts/soak-smp-qemu.py IMAGE --minutes 10              (CI)
    python scripts/soak-smp-qemu.py IMAGE --minutes 240 --cpus 8    (one link of the weekly 12-hour soak)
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
# Six programs print on four CPUs at once, so count the monitor's
# per-process exit lines, which it prints one after another.
FPCHK_DONE = "path=/boot/FPCHK.ELF state=exited code=0"
LEAK_PAGES = 64
# A steady loss of more than this many free pages per hour is a leak.
TREND_PAGES_PER_HOUR = 32


class Log:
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


def free_pages(guest, log):
    mark = len(log.lines)
    guest.check("cat /proc/vmstat", "thp_fallbacks", 20)
    time.sleep(0.5)
    return int(re.search(r"^nr_free_pages (\d+)$", "\n".join(log.lines[mark:]), re.M)[1])


def iteration(guest, log, programs):
    # Type only into an idle monitor: input sent while it prints can be lost.
    mark = len(log.lines)
    guest.send(f"appmulti -t 30 -n {programs} /boot/FPCHK.ELF")
    guest.wait("Multicore EL0 workers=", 120)
    guest.wait("App resources restored", 60)
    time.sleep(0.5)
    cycle = guest.check("cpu cycle 0x2 10", "CPU cycle", 120)
    time.sleep(0.5)
    guest.check("appterm 120 /boot/FORKCHK.ELF storm", "PASS: fork storm reaped 100 children", 140)
    guest.wait("App resources restored", 60)
    time.sleep(0.5)
    audit = guest.check("pageaudit", "page owners checked=", 30)
    time.sleep(0.5)
    vm = guest.check("vmaudit", "vmaudit audits=", 30)
    time.sleep(0.5)
    text = "\n".join(log.lines[mark:])
    exits = [line for line in log.lines[mark:] if "path=/boot/FPCHK.ELF" in line]
    assert text.count(FPCHK_DONE) == programs, (f"{text.count(FPCHK_DONE)} of {programs} FPCHK runs exited 0", exits)
    assert "FAIL: FP/SIMD" not in text, "an FPCHK register check failed"
    assert cycle.startswith("PASS"), cycle
    assert "PASS: page owners checked=" in audit and " mismatched=0" in audit, audit
    assert "PASS: vmaudit" in vm, vm
    assert "FAIL" not in text and "NOT PROTECTED" not in text, [line for line in log.lines[mark:] if "FAIL" in line]
    # The lockup detector (task 585) must not report a working kernel.
    assert "LOCKUP:" not in text, [line for line in log.lines[mark:] if "LOCKUP" in line]
    del log.lines[:mark]


def trend(samples):
    """Least-squares slope of free pages per hour over (seconds, pages) samples."""
    if len(samples) < 3:
        return 0.0
    mean_t = sum(s for s, _ in samples) / len(samples)
    mean_p = sum(p for _, p in samples) / len(samples)
    spread = sum((s - mean_t) ** 2 for s, _ in samples)
    return 0.0 if not spread else sum((s - mean_t) * (p - mean_p) for s, p in samples) / spread * 3600


def write_report(path, cpus, minutes, samples, slope, passed):
    lines = [f"# SMP soak on {cpus} CPUs", "", f"- Requested: {minutes} minutes",
             f"- Iterations: {len(samples)}", f"- Free-page trend: {slope:+.1f} pages/hour "
             f"(budget -{TREND_PAGES_PER_HOUR})", f"- Result: {'PASS' if passed else 'FAIL'}", "",
             "| Iteration | Seconds | Free pages |", "| --- | --- | --- |"]
    lines += [f"| {i} | {s:.0f} | {p} |" for i, (s, p) in enumerate(samples, 1)]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def run(kernel, image, minutes, cpus=4, report=None):
    log = Log()
    iterations, first, last = 0, None, None
    samples, started = [], time.monotonic()
    programs = 6 if cpus <= 4 else 12
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "soak.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", str(cpus),
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("smpstart", f"Secondary CPUs online={cpus - 1}", 60)
                guest.check("smpirq on", "Secondary SGI routes ready")
                guest.check(f"proclimits {programs + 2} 3", f"Process capacity: foreground={programs + 2}")
                deadline = time.monotonic() + minutes * 60
                while time.monotonic() < deadline or not iterations:
                    try:
                        iteration(guest, log, programs)
                    except (AssertionError, RuntimeError):
                        print("\n".join(log.lines[-30:]), flush=True)
                        if report:
                            write_report(report, cpus, minutes, samples, trend(samples), False)
                        raise
                    iterations += 1
                    free = free_pages(guest, log)
                    first = free if first is None else first
                    last = free
                    samples.append((time.monotonic() - started, free))
                    print(f"soak iteration {iterations}: free_pages={free}", flush=True)
            finally:
                process.kill()
                process.wait()
    slope = trend(samples)
    passed = first - last <= LEAK_PAGES and slope >= -TREND_PAGES_PER_HOUR
    if report:
        write_report(report, cpus, minutes, samples, slope, passed)
    assert first - last <= LEAK_PAGES, f"free pages fell from {first} to {last} over {iterations} iterations"
    assert slope >= -TREND_PAGES_PER_HOUR, f"free pages trend {slope:+.1f}/hour over {iterations} iterations"
    print(f"PASS: {iterations} soak iterations in {minutes} minutes on {cpus} CPUs; free pages {first} -> {last}, "
          f"trend {slope:+.1f} pages/hour.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--minutes", type=float, default=10)
    parser.add_argument("--cpus", type=int, choices=(4, 8), default=4)
    parser.add_argument("--report", type=Path, help="write the trend report (Markdown) here")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.minutes, options.cpus, options.report)
