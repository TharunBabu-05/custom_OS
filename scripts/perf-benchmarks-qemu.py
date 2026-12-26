"""Deterministic kernel performance results for the regression gate (task 621).

QEMU's -icount mode advances guest time by executed instructions instead of
host time, so a guest-measured time repeats to within a few hundredths of
a percent from run to run and from runner to runner. Under it this script
boots the handoff-test kernel with boot statistics on and records, through
record_metric(), each as a gated metric (lower is better):

- boot.monitor_ready_ms: the kernel's own boot timeline to monitor-ready;
- perf.<name>_us: each result of the default PERF.ELF suite (page faults,
  memcpy, pipe and the others it runs);
- perf.fill64_thp_us and perf.fill64_pages_us: a 64 MiB anonymous fill with
  transparent 2 MiB blocks on and off.

scripts/perf-history.py compares them with the last 10 commits. Times here
are guest instruction counts, not real time.

perf.fork_us is recorded but not gated: fork loads the child from the boot
disk, and with sleep=off the guest clock skips ahead while it waits for the
host's disk I/O, by an amount that depends on the host. On CI it moved
between 16.1 and 20.7 ms from run to run while every CPU-only result
agreed to 0.01 %.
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
# Results that wait for host disk I/O (see the module description).
UNGATED = {"perf.fork_us"}
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
ICOUNT = "shift=4,align=off,sleep=off"


def collect(guest, command, until, timeout):
    """Send command and return the lines printed until a line contains until."""
    guest.send(command)
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(1, deadline - time.monotonic()))
        lines.append(line)
        if until in line:
            return lines
    raise RuntimeError(f"{command!r} did not finish:\n" + "\n".join(lines))


def perf_records(lines):
    return [json.loads(m[1]) for line in lines for m in [re.search(r"PERF (\{.*\})", line)] if m]


def run(kernel, image):
    results = {}
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "perf.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-icount", ICOUNT, "-display", "none", "-monitor", "none", "-net", "none", "-serial",
                "stdio", "-kernel", str(kernel), "-append", "ouros.startup=monitor ouros.bootstats=on", "-drive",
                f"file={disk},if=none,format=raw,id=m", "-device", "qemu-xhci,id=xhci,p3=0", "-device",
                "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                hz = int(re.search(r"counter_hz=(\d+)", guest.wait("Boot timing origin=", 120))[1])
                ready = guest.wait("Boot stage monitor-ready", 120)
                results["boot.monitor_ready_ms"] = int(re.search(r"elapsed_ticks=(\d+)", ready)[1]) * 1000 / hz
                guest.wait("Kernel monitor ready", 60)
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32", 60)
                guest.check("irqinit", "GICv2 initialization", 20)
                guest.check("timerstart", "Periodic physical timer started", 20)
                for record in perf_records(collect(guest, "appterm 120 /boot/PERF.ELF", "App resources restored", 300)):
                    results[f"perf.{record['name']}_us"] = record["us"]
                time.sleep(0.5)
                for mode, name in (("on", "perf.fill64_thp_us"), ("off", "perf.fill64_pages_us")):
                    guest.check(f"thp {mode}", "Transparent 2 MiB blocks", 20)
                    time.sleep(0.3)
                    records = perf_records(collect(guest, "appterm 120 /boot/PERF.ELF fill 64", "App resources restored",
                                                   300))
                    results[name] = next(r["us"] for r in records if r["name"] == "fill")
                    time.sleep(0.5)
            finally:
                process.kill()
                process.wait()
    assert len(results) >= 5, results
    for name, value in sorted(results.items()):
        DIAG["record_metric"](name, value, "ms" if name.endswith("_ms") else "us", "lower",
                              gate=name not in UNGATED)
    summary = ", ".join(f"{name}={value:g}" for name, value in sorted(results.items()))
    print(f"PASS: {len(results)} deterministic results under -icount {ICOUNT}: {summary}.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
