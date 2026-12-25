"""Measure how long the AArch64 kernel blocks and compare it with the budget.

Runs a fixed EL0 workload in QEMU (a user program, a faulting program and the
four-CPU syscall fuzzer) twice in one boot and reads the "kernellatency"
monitor counters after each pass. Each handled EL0 exception runs with IRQs
masked on the boot CPU, so max_us is the longest stretch nothing else could
run on it.

QEMU translates each kernel code path to host code the first time it runs,
which adds milliseconds that hardware does not spend. The first (cold) pass is
therefore reported for information only; the budget in
docs/kernel-latency-budget.json applies to the second (warm) pass
(docs/adr/0006-kernel-concurrency.md).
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
BUDGET = ROOT / "docs/kernel-latency-budget.json"


def workload(guest):
    guest.check("kernellatency reset", "Kernel latency counters reset.")
    guest.send("appterm 5 /boot/HELLO.ELF")
    guest.wait("App resources restored; monitor ready.")
    guest.send("appterm 5 /boot/FAULT.ELF")
    guest.wait("App resources restored; monitor ready.")
    guest.check("smpstart", "Secondary CPUs online=3")
    guest.check("smpirq on", "Secondary SGI routes ready")
    ids = re.findall(r"\bUOS_SYS_\w+\s*=\s*\d+", (ROOT / "include/user_abi.h").read_text())
    guest.send("appmulti -t 15 " + " ".join(["/boot/SVCFUZZ.ELF"] * 4))
    for _ in range(4):
        guest.wait(f"PASS: SVCFUZZ covered {len(ids)} syscall IDs", 24)
    guest.wait("App resources restored")
    guest.check("smpirq off", "Secondary SGI routes released")
    guest.check("smpstop", "Secondary CPU stacks released")
    summary = guest.check("kernellatency", "Kernel latency v1 samples=")
    slowest = [guest.wait("Kernel latency slowest source=") for _ in range(5)]
    return summary, slowest, dict(re.findall(r"(\w+)=(\S+)", summary))


def measure(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "latency.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
                "-smp", "4", "-m", "256", "-display", "none", "-monitor", "none", "-net", "none",
                "-serial", "stdio", "-kernel", str(kernel), "-append", "ouros.startup=monitor",
                "-device", "qemu-xhci,id=xhci,p3=0", "-drive", f"file={disk},if=none,format=raw,id=fixture",
                "-device", "usb-storage,bus=xhci.0,drive=fixture"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                cold = workload(guest)
                warm = workload(guest)
            finally:
                process.kill()
                process.wait()
    return cold, warm


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--report", action="store_true", help="Print the measurements without checking the budget")
    options = parser.parse_args()
    cold, warm = measure(options.kernel.resolve(), options.image.resolve())
    for name, (summary, slowest, _) in (("cold pass (includes QEMU code translation)", cold), ("warm pass", warm)):
        print(f"== {name}")
        print(summary)
        for line in slowest:
            print(line)
    if options.report:
        return
    fields = warm[2]
    budget = json.loads(BUDGET.read_text(encoding="utf-8"))
    samples, max_us = int(fields["samples"]), int(fields["max_us"])
    over = int(fields["lt100ms"]) + int(fields["lt1s"]) + int(fields["ge1s"])
    if samples < budget["min_samples"]:
        raise SystemExit(f"Only {samples} exceptions measured; expected at least {budget['min_samples']}")
    if max_us > budget["max_us"]:
        raise SystemExit(f"Longest warm kernel block {max_us} us exceeds the budget of {budget['max_us']} us "
                         f"({fields['max_source']}). See {BUDGET.relative_to(ROOT)}.")
    if over > budget["max_over_10ms"]:
        raise SystemExit(f"{over} warm exceptions blocked for 10 ms or more; the budget allows {budget['max_over_10ms']}.")
    DIAG["record_metric"]("kernel.latency_max_us", max_us, "us", "lower")  # task 621
    print(f"PASS: warm kernel blocks at most {max_us} us across {samples} exceptions "
          f"(budget {budget['max_us']} us, {over} at or over 10 ms).")


if __name__ == "__main__":
    main()
