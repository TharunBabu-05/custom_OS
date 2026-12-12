"""Boot four x86 CPUs repeatedly and keep the diagnostic transcript for each run."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import runpy

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]


def check(kernel, disk, logs, index):
    qemu = ROOT / ".dist/qemu/qemu-system-x86_64.exe"
    command = [qemu, "-machine", "pc,accel=tcg", "-cpu", "qemu64", "-smp", "4", "-m", "128",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", kernel,
               "-drive", f"file={disk},if=none,format=raw,id=boot,readonly=on",
               "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=4"]
    log = logs / f"run-{index:02d}.log"
    with Guest(qemu, kernel, disk, 0, log, command=command) as guest:
        guest.wait("OurOS EL0 shell")
        guest.send("run /boot/X86SMP.ELF")
        status = guest.wait(r"^child exit=(\d+)$")
        marker = "PASS: x86_64 AP preemptive Ring 3 scheduling and cross-CPU TLB shootdown verified."
        if status[1] != "0" or marker not in guest.lines:
            raise RuntimeError(f"x86 SMP run {index} failed. See {log}\n" + "\n".join(guest.lines[-10:]))
        guest.send("exit")
        if guest.process.wait(timeout=10) != 33:
            raise RuntimeError(f"x86 SMP run {index} did not shut down cleanly. See {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("disk", type=Path)
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument("--logs", type=Path, default=ROOT / "build/x86-smp-repeat")
    args = parser.parse_args()
    if args.runs < 2:
        parser.error("at least two runs are needed for concurrent verification")
    args.logs.mkdir(parents=True, exist_ok=True)
    for index in range(1, args.runs - 1):
        check(args.kernel, args.disk, args.logs, index)
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [pool.submit(check, args.kernel, args.disk, args.logs, index) for index in (args.runs - 1, args.runs)]
        for job in jobs:
            job.result()
    print(f"PASS: {args.runs} four-CPU x86 SMP boots, including two concurrent QEMU guests.")


if __name__ == "__main__":
    main()
