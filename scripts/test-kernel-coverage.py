#!/usr/bin/env python3
"""Run QEMU suites on a coverage kernel and enforce the shared-core floor (task 618).

Builds scripts/build.ps1 -Target handoff-test -KernelCoverage (unless
--no-build), puts that kernel in build/handoff-test for the duration (the
suites boot that path) and puts the normal kernel back afterwards, runs each
suite with scripts/kcov on PYTHONPATH so sitecustomize.py saves the guests'
coverage maps, then merges them with scripts/kernel-coverage.py.

    python scripts/test-kernel-coverage.py IMAGE [--update] [--suites a,b]
"""

import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
NORMAL = ROOT / "build/handoff-test"
COVERAGE = ROOT / "build/kcov/handoff-test"
DUMPS = ROOT / "build/kcov-dumps"
FILES = ("kernel.bin", "kernel.elf", "kernel.map")
# Suites that exercise the shared process, syscall and scheduler core.
SUITES = {
    "threads": ["scripts/test-threads-qemu.py", "{image}"],
    "signals": ["scripts/test-signals-qemu.py", "{image}"],
    "credentials": ["scripts/test-credentials-qemu.py", "{image}"],
    "event-set": ["scripts/test-event-set-qemu.py", "{image}"],
    "limits": ["scripts/test-limits-qemu.py", "{image}"],
    "jobctl": ["scripts/test-jobctl-qemu.py", "{image}"],
    "sandbox": ["scripts/test-sandbox-qemu.py", "{image}"],
    "checkpoint": ["scripts/test-checkpoint-qemu.py", "{image}"],
    "secmon": ["scripts/test-secmon-qemu.py", "{image}"],
    # Without a profiled child, kernel/process/profile.c ran only when a timer
    # interrupt happened to end a user slice, so its floor failed at random.
    # uprof samples a 3 s hot loop, which runs start, sample, copy and free.
    "uprof": ["scripts/test-uprof-qemu.py", "{image}"],
}


def monitor_check(image):
    """The kernel's own view: `kcov` counts blocks and names the map QMP saves."""
    diag = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
    symbols = runpy.run_path(str(ROOT / "scripts/kernel-coverage.py"))["elf_tables"]((COVERAGE / "kernel.elf").read_bytes())[1]
    disk = DUMPS.parent / "kcov-monitor.img"
    shutil.copyfile(image, disk)
    args = [str(diag["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-m", "256",
            "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(COVERAGE / "kernel.bin"), "-append", "ouros.startup=monitor",
            "-drive", f"file={disk},if=none,format=raw,id=m", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    try:
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = diag["Console"](process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                line = guest.check("kcov", "KCOV on blocks_hit=")
            finally:
                process.kill()
                process.wait()
    finally:
        disk.unlink(missing_ok=True)
    fields = dict(re.findall(r"(\w+)=(0x[0-9a-fA-F]+|\d+)", line))
    hit, address = int(fields["blocks_hit"]), int(fields["map"], 16)
    if hit < 1000 or address != symbols["kcov_map"][0]:
        sys.exit(f"FAIL: kcov reported {line!r}; expected over 1000 blocks at {symbols['kcov_map'][0]:#x}")
    print(f"PASS: the coverage kernel's kcov command reports {hit} blocks after boot at the ELF's kcov_map.",
          flush=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("image", type=Path)
    cli.add_argument("--suites", default=",".join(SUITES))
    cli.add_argument("--no-build", action="store_true")
    cli.add_argument("--update", action="store_true", help="raise docs/kernel-coverage-floor.json")
    args = cli.parse_args()
    image = args.image.resolve(strict=True)
    names = [name for name in args.suites.split(",") if name]
    unknown = [name for name in names if name not in SUITES]
    if unknown:
        sys.exit(f"Unknown suites: {', '.join(unknown)}")
    if not args.no_build:
        subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                        str(ROOT / "scripts/build.ps1"), "-Target", "handoff-test", "-KernelCoverage"],
                       cwd=ROOT, check=True)
    shutil.rmtree(DUMPS, ignore_errors=True)
    DUMPS.mkdir(parents=True)
    monitor_check(image)
    saved = ROOT / "build/kcov-normal-kernel"
    shutil.rmtree(saved, ignore_errors=True)
    saved.mkdir(parents=True)
    for name in FILES:
        if (NORMAL / name).exists():
            shutil.copy2(NORMAL / name, saved / name)
    environment = dict(os.environ, PYTHONPATH=str(ROOT / "scripts/kcov"), OUROS_KCOV_DIR=str(DUMPS))
    failed = []
    try:
        NORMAL.mkdir(parents=True, exist_ok=True)
        for name in FILES:
            shutil.copy2(COVERAGE / name, NORMAL / name)
        for name in names:
            command = [sys.executable] + [part.format(image=image) for part in SUITES[name]]
            # The coverage kernel runs slower; a suite that misses a timing
            # budget under host load gets one more run, reported as such.
            for attempt in (1, 2):
                started = time.monotonic()
                result = subprocess.run(command, cwd=ROOT, env=environment)
                note = "" if attempt == 1 else " on its second run"
                print(f"{'PASS' if not result.returncode else 'FAIL'}: {name} on the coverage kernel{note} "
                      f"({time.monotonic() - started:.0f}s)", flush=True)
                if not result.returncode:
                    break
            if result.returncode:
                failed.append(name)
    finally:
        for name in FILES:
            if (saved / name).exists():
                shutil.copy2(saved / name, NORMAL / name)
            else:
                (NORMAL / name).unlink(missing_ok=True)
        shutil.rmtree(saved, ignore_errors=True)
    if failed:
        sys.exit(f"FAIL: suites failed on the coverage kernel: {', '.join(failed)}")
    merge = [sys.executable, str(ROOT / "scripts/kernel-coverage.py"), "--elf", str(COVERAGE / "kernel.elf"),
             "--dumps", str(DUMPS)]
    if args.update:
        merge.append("--update")
    return subprocess.run(merge, cwd=ROOT).returncode


if __name__ == "__main__":
    sys.exit(main())
