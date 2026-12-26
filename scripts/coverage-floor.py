"""Measure kernel line coverage under the host suites and enforce a floor (kernel plan task 561).

Each suite in SUITES is built with gcc --coverage at -O0 into its own
directory, run, and gcov reports the lines executed in each tracked kernel
source. A file covered by several suites takes its best result. Every file
must stay at or above its floor in docs/coverage-floor.json, and the
line-weighted total above "total". Floors only rise: --update rewrites the
file from this run, never lowering an existing value.

    python scripts/coverage-floor.py --host-compiler PATH [--update]
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FLOOR = ROOT / "docs/coverage-floor.json"
COMMON = ["-std=c11", "-O0", "-Iinclude", "--coverage", "-DOUROS_SELFTESTS"]
SUITES = {
    "ktest": (["tests/ktest_host.c", "kernel/ktest/runner.c", "kernel/ktest/memory.c", "kernel/ktest/scheduler.c",
               "kernel/ktest/vfs.c", "kernel/memory/pages.c", "kernel/memory/map.c", "kernel/memory/heap.c",
               "filesystem/ramfs.c", "kernel/scheduler/deadline_queue.c", "kernel/scheduler/run_queue.c",
               "kernel/scheduler/edf.c"], []),
    "run-queue": (["tests/run_queue_host.c", "kernel/scheduler/run_queue.c", "kernel/scheduler/edf.c"], []),
    "user-vm": (["tests/user_vm_host.c", "kernel/process/user_vm.c", "kernel/memory/mmu_tables.c", "lib/sha256.c",
                 "lib/crypto.c"], []),
    "block-queue": (["tests/block_queue_host.c", "drivers/storage/block_queue.c", "drivers/storage/block.c"], []),
    "heap": (["tests/heap_host.c", "kernel/memory/heap.c"], []),
    "lockup": (["tests/lockup_host.c", "kernel/scheduler/lockup_policy.c"], []),
    "idle-governor": (["tests/idle_governor_host.c", "kernel/scheduler/idle_governor.c"], []),
}
TRACKED = ["kernel/scheduler/run_queue.c", "kernel/scheduler/edf.c", "kernel/scheduler/deadline_queue.c",
           "kernel/scheduler/lockup_policy.c", "kernel/scheduler/idle_governor.c",
           "kernel/process/user_vm.c", "kernel/memory/pages.c", "kernel/memory/heap.c",
           "drivers/storage/block_queue.c", "filesystem/ramfs.c"]


def build_and_run(compiler, gcov, name, sources, arguments, work):
    out = work / name
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    objects = []
    for source in sources:
        obj = out / (Path(source).stem + ".o")
        subprocess.run([compiler, *COMMON, "-c", str(ROOT / source), "-o", str(obj)], cwd=ROOT, check=True)
        objects.append(str(obj))
    exe = out / f"{name}.exe"
    subprocess.run([compiler, "--coverage", *objects, "-o", str(exe)], cwd=ROOT, check=True)
    result = subprocess.run([str(exe), *arguments], cwd=ROOT, capture_output=True, text=True)
    if result.returncode:
        sys.exit(f"FAIL: suite {name} failed under coverage:\n{result.stdout[-2000:]}{result.stderr[-2000:]}")
    covered = {}
    for source in sources:
        if source not in TRACKED:
            continue
        obj = out / (Path(source).stem + ".o")
        report = subprocess.run([gcov, "-n", "-o", str(obj), str(ROOT / source)], cwd=out, capture_output=True,
                                text=True).stdout
        match = re.search(r"File '[^']*" + re.escape(Path(source).name) + r"'\s*\nLines executed:([\d.]+)% of (\d+)",
                          report)
        if match:
            covered[source] = (float(match[1]), int(match[2]))
    return covered


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--host-compiler", default=os.environ.get("OUROS_HOST_CC", "gcc"))
    parser.add_argument("--update", action="store_true", help="raise the floors to this run's results")
    options = parser.parse_args()
    compiler = options.host_compiler
    gcov = str(Path(compiler).with_name("gcov" + Path(compiler).suffix)) if Path(compiler).parent != Path() else "gcov"
    if not shutil.which(gcov) and not Path(gcov).exists():
        gcov = "gcov"
    work = ROOT / "build/coverage"
    best = {}
    for name, (sources, arguments) in SUITES.items():
        for source, (percent, lines) in build_and_run(compiler, gcov, name, sources, arguments, work).items():
            if source not in best or percent > best[source][0]:
                best[source] = (percent, lines)
    missing = sorted(set(TRACKED) - set(best))
    if missing:
        sys.exit(f"FAIL: no coverage data for {' '.join(missing)}")
    total_lines = sum(lines for _, lines in best.values())
    total = sum(percent * lines for percent, lines in best.values()) / total_lines
    floor = json.loads(FLOOR.read_text(encoding="utf-8")) if FLOOR.exists() else {"files": {}, "total": 0}
    failures = [f"{source} {percent:.1f}% < floor {floor['files'][source]}%"
                for source, (percent, _) in sorted(best.items())
                if source in floor["files"] and percent + 1e-9 < floor["files"][source]]
    if total + 1e-9 < floor.get("total", 0):
        failures.append(f"total {total:.1f}% < floor {floor['total']}%")
    for source, (percent, lines) in sorted(best.items()):
        print(f"{source}: {percent:.1f}% of {lines} lines (floor {floor['files'].get(source, '-')})")
    if options.update:
        files = {source: max(floor["files"].get(source, 0), int(percent)) for source, (percent, _) in best.items()}
        FLOOR.write_text(json.dumps({"description": floor.get("description", __doc__.splitlines()[0]),
                                     "files": dict(sorted(files.items())),
                                     "total": max(floor.get("total", 0), int(total))}, indent=2) + "\n",
                         encoding="utf-8")
    if failures and not options.update:
        sys.exit("FAIL: coverage fell below its floor:\n" + "\n".join(failures))
    print(f"PASS: {len(best)} kernel sources at or above their coverage floors; total {total:.1f}% of "
          f"{total_lines} lines.")


if __name__ == "__main__":
    main()
