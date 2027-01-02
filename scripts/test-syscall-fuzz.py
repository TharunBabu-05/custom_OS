#!/usr/bin/env python3
"""Syscall fuzzing and conformance on AArch64, RV64 and x86-64 (task 615).

For each architecture this boots a disposable guest (scripts/test-cross-arch.py),
then:

1. replays every input in tests/fuzz/syscall/regressions.txt (inputs that
   once crashed or hung the kernel, plus kept corpus entries); each must end
   with the kernel alive;
2. replays tests/fuzz/syscall/conformance.txt, whose lines pair an input with
   the result of each call, the same on every architecture or recorded per
   architecture where the RV64 and x86-64 runtimes still differ (closing the
   syscall conformance item left open by kernel plan task 561);
3. runs `sysfuzz run SECONDS SEED`. On AArch64 a -KernelCoverage kernel
   (build/kcov/handoff-test, from scripts/test-kernel-coverage.py) makes the
   campaign coverage-guided; without one, and on RV64 and x86-64, inputs are
   generated unguided.

A kernel failure (QEMU exit, panic, KASAN, lockup, or a missing PASS line)
saves the last input the guest printed to build/syscall-fuzz/crash-ARCH.txt:
fix the bug, then add the input to regressions.txt. The corpus of each run is
saved beside it.

    python scripts/test-syscall-fuzz.py --image IMAGE [--seconds 60] [--seed N] [--arch aarch64,...]
"""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
CROSS = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
OUT = ROOT / "build/syscall-fuzz"
CORPUS = ROOT / "tests/fuzz/syscall"
FAILURE = re.compile(r"KASAN|LOCKUP:|LOCKDEP:|DATARACE|Kernel panic|EL1 exception|Unhandled exception|kernel halted",
                     re.IGNORECASE)


def entries(path):
    """Non-empty, non-comment lines."""
    if not path.exists():
        return []
    return [line.strip() for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")]


def check_alive(guest, arch, what):
    bad = [line for line in guest.lines if FAILURE.search(line)]
    if bad:
        raise RuntimeError(f"{arch}: kernel failure during {what}: {bad[0]}")


def replay(guest, arch, text):
    """Run one input in a `sysfuzz replay -` session; return each call's result.

    Shell and console lines hold 127 bytes, so each call goes on its own line."""
    for call in text.split("/"):
        guest.send(call)
    guest.send("go")
    match = guest.wait(r"^SYSFUZZ result( -?\d+)*$|^SYSFUZZ bad call", 60)
    line = match.group(0)
    if "bad call" in line:
        raise RuntimeError(f"{arch}: sysfuzz could not parse {text}")
    guest.wait(r"SYSFUZZ replayed \d+ calls; the kernel survived", 60)
    check_alive(guest, arch, f"replay of {text}")
    return [int(value) for value in line.split()[2:]]


def replay_session(guest, arch, inputs):
    """Replay inputs in one session; return their results in order."""
    guest.send("run -t 300 /boot/SYSFUZZ.ELF replay -")
    guest.wait("SYSFUZZ ready", 30)
    results = [replay(guest, arch, text) for text in inputs]
    guest.send("end")
    guest.wait(rf"PASS: SYSFUZZ replayed {len(inputs)} inputs from the console", 30)
    guest.wait(r"^child exit=0$", 30)
    return results


def campaign(guest, arch, seconds, seed):
    guest.send(f"run -t {seconds + 120} /boot/SYSFUZZ.ELF run {seconds} {seed}")
    last, corpus, summary = None, [], None
    failure = "the campaign did not finish"
    deadline = time.monotonic() + seconds + 150
    while time.monotonic() < deadline:
        try:
            line = guest.wait(r".", max(1, deadline - time.monotonic())).string
        except (RuntimeError, TimeoutError):
            break
        if line.startswith("SYSFUZZ exec "):
            last = line[len("SYSFUZZ exec "):]
        elif line.startswith("SYSFUZZ corpus "):
            corpus.append(line[len("SYSFUZZ corpus "):])
        elif line.startswith("FAIL: SYSFUZZ "):
            failure = line.removeprefix("FAIL: ")
            break
        elif FAILURE.search(line):
            break
        elif "PASS: SYSFUZZ ran" in line:
            summary = line
            break
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / f"corpus-{arch}.txt").write_text("".join(f"{entry}\n" for entry in corpus), encoding="utf-8")
    if summary is None:
        detail = f"{arch}: {failure}"
        if last:
            artifact = OUT / f"crash-{arch}.txt"
            artifact.write_text(last + "\n", encoding="utf-8")
            detail += f"; last input saved to {artifact}: {last}"
        raise RuntimeError(detail)
    guest.wait(r"^child exit=0$", 60)
    check_alive(guest, arch, "the campaign")
    return summary


def run_arch(arch, image, seconds, seed, work, riscv_shared):
    disk = work / f"{arch}.img"
    shared = arch == "riscv64" and riscv_shared is not None
    kernel = None
    if shared:
        source = riscv_shared / "OurOS-QEMU-RV64-root.img"
        kernel = riscv_shared / "OurOS-QEMU-RV64.img"
    else:
        source = image if arch == "aarch64" else ROOT / CROSS["DISKS"][arch]
    shutil.copyfile(source, disk)
    coverage = ROOT / "build/kcov/handoff-test/kernel.bin"
    if arch == "aarch64" and coverage.exists():
        kernel = coverage
    with CROSS["start"](arch, disk, work / f"{arch}-fuzz.log", kernel) as guest:
        if shared:
            guest.wait("OurOS: RV64 shared process, syscall and VFS core", 60)
        CROSS["shell"](guest, arch)
        if arch == "x86_64":
            guest.app("run -t 10 /boot/SYSFUZZ.ELF check-wait",
                      "PASS: SYSFUZZ wait budget cancelled and reaped a yielding child.", timeout=15)
        regressions = entries(CORPUS / "regressions.txt")
        checks = []
        for line in entries(CORPUS / "conformance.txt"):
            text, *expected = line.split()
            per_arch = dict(item.split(":", 1) for item in expected if ":" in item)
            listed = per_arch.get("aarch64" if shared else arch) if per_arch else expected[0]
            if listed is None:
                raise RuntimeError(f"{arch}: conformance.txt has no result for {text}")
            checks.append((text, [int(value) for value in listed.split(",")]))
        results = replay_session(guest, arch, regressions + [text for text, _ in checks])
        mismatches = [f"{text}: expected {want}, got {got}"
                      for (text, want), got in zip(checks, results[len(regressions):]) if got != want]
        if mismatches:
            raise RuntimeError(f"{arch}: conformance differs:\n" + "\n".join(mismatches))
        summary = campaign(guest, arch, seconds, seed)
        summary_line = (f"{len(regressions)} regressions replayed, "
                        f"{len(checks)} conformance inputs match; {summary}")
        CROSS["stop"](guest, arch)
    return summary_line


def main():
    cli = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    cli.add_argument("--image", type=Path, required=True, help="AArch64 two-partition boot image")
    cli.add_argument("--seconds", type=int, default=60)
    cli.add_argument("--seed", type=int, default=int(time.time()) % 100000)
    cli.add_argument("--arch", default=",".join(CROSS["ARCH"]))
    cli.add_argument("--riscv-shared", type=Path, metavar="BUILD_DIR", help="Check shared RV64 against the common ABI")
    args = cli.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    results, errors = {}, []
    with tempfile.TemporaryDirectory(dir=OUT) as raw:
        work = Path(raw)
        for arch in args.arch.split(","):
            try:
                results[arch] = run_arch(arch, args.image.resolve(strict=True), args.seconds, args.seed, work,
                                         args.riscv_shared.resolve(strict=True) if args.riscv_shared else None)
                print(f"PASS: {arch}: {results[arch]}", flush=True)
            except (OSError, RuntimeError, TimeoutError, subprocess.TimeoutExpired) as error:
                errors.append(str(error))
                print(f"FAIL: {error}", flush=True)
            for log in work.glob("*.log"):
                shutil.copy2(log, OUT / log.name)
    if errors:
        sys.exit(f"FAIL: syscall fuzzing (seed {args.seed}): " + "; ".join(errors))
    print(f"PASS: syscall fuzzing and conformance on {', '.join(results)} (seed {args.seed}).")


if __name__ == "__main__":
    main()
