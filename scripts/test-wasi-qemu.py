"""WASI preview 1 programs under uwasm (task 608).

`--fixtures DIR` compiles tests/wasi/w*_*.c with Clang for wasm32-wasip1
into DIR/QTESTW0.BIN..QTESTW9.BIN, which the image build places in /boot.
The run mode boots that image, sets UTC, and runs each program unchanged
with `UWASM.ELF --wasi`: output, arguments, environment, both clocks and a
poll_oneoff sleep, random bytes, files and directories in a preopened
/work (RAMFS /tmp), refused escapes from the preopen, an exit status and a
compute-bound program. Without --dir the file program has no directory to
use.
"""

import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
UWASM = "/boot/UWASM.ELF --wasi"
CASES = [
    ("", "0", "", r"^hello from wasm32-wasi$", 0),
    ("", "1", " alpha beta", r"^argc=3 args=alpha,beta$", 0),
    ("--env GREETING=hi ", "2", "", r"^greeting=hi vars=1$", 0),
    ("", "3", "", r"^slept_ms=30 realtime=utc$", 0),
    ("", "4", "", r"^random ok$", 0),
    ("--dir /work:/tmp ", "5", "", r"^files ok bytes=18$", 0),
    ("--dir /work:/tmp ", "6", "", r"^dirs ok entries=3$", 0),
    ("--dir /work:/tmp ", "7", "", r"^sandbox ok refused=6$", 0),
    ("", "8", "", r"^exiting with 42$", 42),
    ("", "9", "", r"^primes_sum=454396537 fib25=75025$", 0),
    ("", "5", "", None, 1),  # no preopen: the file program cannot reach any directory
]


def build(output):
    clang = Path(os.environ.get("OUROS_CLANG") or ROOT / ".dist/msys-clang/clang64/bin/clang.exe")
    output.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
    for source in sorted((ROOT / "tests/wasi").glob("w*_*.c")):
        target = output / f"QTESTW{source.name[1]}.BIN"
        subprocess.run([str(clang), "--target=wasm32-wasip1", "-O2", "-nostdlib", "-ffreestanding", "-Wall", "-Wextra",
                        "-Werror", "-Wl,--no-entry", "-Wl,--export=_start", "-Wl,-z,stack-size=16384", "-o",
                        str(target), str(source)], check=True, env=env)
        data = target.read_bytes()
        assert data[:8] == b"\0asm\1\0\0\0" and len(data) < 65536, target
    print(f"PASS: compiled {len(list(output.glob('QTESTW*.BIN')))} WASI programs into {output}.")


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
            "-device", "virtio-rng-device", "-drive",
            f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    results = []
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("utc set 2027-01-01T00:00:00Z", "source=operator")
            guest.check("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            for options, index, extra, _, _ in CASES:
                guest.send(f"{UWASM} {options}/boot/QTESTW{index}.BIN{extra}")
                lines = []
                while True:
                    line = guest.wait("", 120).strip()
                    lines.append(line)
                    if line.startswith("child exit="):
                        break
                results.append(lines)
                time.sleep(0.5)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    for (options, index, extra, pattern, status), lines in zip(CASES, results):
        assert lines[-1] == f"child exit={status}", (index, lines)
        if pattern:
            assert any(re.match(pattern, line) for line in lines), (index, pattern, lines)
    print(f"PASS: {len(CASES) - 1} WASI programs compiled on the host for wasm32-wasip1 ran unchanged under uwasm "
          "(output, arguments, environment, clocks and sleep, random, files and directories in a preopen, six "
          "refused escapes, exit status 42, compute), and without a preopen the file program had no directory.",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--fixtures", type=Path)
    mode.add_argument("--image", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    args = parser.parse_args()
    if args.fixtures:
        build(args.fixtures.resolve())
    else:
        run(args.kernel.resolve(), args.image.resolve())


if __name__ == "__main__":
    main()
