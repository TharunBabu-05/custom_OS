"""Run the in-kernel unit tests (monitor command ktest) in QEMU.

The kernel runs every suite on the boot CPU, then again with the three
secondary CPUs online, on Cortex-A53 and Cortex-A76. Each run must report
no failed case and at least as many cases as the host build of the same
suites (tests/ktest_host.c).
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
SUMMARY = re.compile(r"ktest: (\d+) suites, (\d+) cases, (\d+) checks, (\d+) failed")


def boot(cpu, kernel):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", cpu, "-smp", "4", "-m", "256",
            "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def run_suites(guest, label):
    guest.send("ktest")
    line = guest.wait("ktest: ", 60)
    match = SUMMARY.search(line)
    assert match, line
    suites, cases, checks, failed = map(int, match.groups())
    failures = [text for text in guest.recent if text.startswith("KTEST FAIL")]
    assert suites == 3 and cases >= 11 and failed == 0, "\n".join([line] + failures)
    print(f"PASS: {label}: {cases} cases, {checks} checks, 0 failed.", flush=True)


def run(kernel):
    for cpu in ("cortex-a53", "cortex-a76"):
        with boot(cpu, kernel) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                run_suites(guest, f"{cpu} boot CPU")
                guest.check("smpstart", "Secondary CPUs online=3")
                run_suites(guest, f"{cpu} with four CPUs online")
                guest.check("smpstop", "Secondary CPU stacks released")
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    run(parser.parse_args().kernel.resolve())
