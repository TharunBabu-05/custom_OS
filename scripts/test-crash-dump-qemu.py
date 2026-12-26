"""Kernel crash dumps from five seeded panics (task 616).

For each kind (`panictest null|write|undef|bug|align`) the kernel panics,
copies its registers, backtrace and memory into the retained crash record,
and halts. A warm reset (QMP system_reset) keeps RAM; after `datainit` the
next boot writes /data/kernel.core. UCRASH.ELF then reads that dump: the
exception class must match the kind, the backtrace must name the probe
function and its caller with no symbol file, the dump must hold more than
the stack, and `mem=x0` must show the marker the probe pointed x0 at.
"""

import argparse
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console, reset, local_port, QEMU = DIAG["Console"], DIAG["reset"], DIAG["local_port"], DIAG["QEMU"]
MARKER = "OUROS-PANICTEST"
KINDS = {
    "null": ("data abort", "translation"),
    "write": ("data abort", "permission"),
    "undef": ("unknown instruction", None),
    "bug": ("BRK", None),
    "align": ("data abort", "alignment"),
}


def collect(guest, command, timeout=60):
    guest.send(command)
    lines = []
    while True:
        line = guest.wait("", timeout)
        lines.append(line)
        if "App resources restored" in line:
            return lines


def bring_up(guest):
    guest.wait("Kernel monitor ready", 120)
    time.sleep(0.5)
    guest.check("storageinit", "/boot: FAT32", 60)
    guest.check("irqinit", "GICv2 initialization")
    guest.check("timerstart", "Periodic physical timer started")


def run(kernel, image):
    qmp = local_port()
    results = []
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "crash.img"
        shutil.copyfile(image, disk)
        args = [str(QEMU), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio",
                "-qmp", f"tcp:127.0.0.1:{qmp},server=on,wait=off", "-kernel", str(kernel),
                "-append", "ouros.startup=monitor ouros.crash=on", "-device", "qemu-xhci,id=xhci,p3=0",
                "-drive", f"file={disk},if=none,format=raw,id=fixture",
                "-device", "usb-storage,bus=xhci.0,drive=fixture"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                bring_up(guest)
                guest.check("datainit", "/data:", 60)
                for kind in KINDS:
                    guest.send(f"panictest {kind}")
                    guest.wait("EL1 crash", 20)
                    guest.wait(f"panictest_{kind}+", 20)
                    time.sleep(0.5)
                    reset(qmp)
                    bring_up(guest)
                    guest.send("datainit")
                    guest.wait("ELF core saved to /data/kernel.core", 60)
                    time.sleep(0.5)
                    report = collect(guest, "appterm 30 /boot/UCRASH.ELF /data/kernel.core all")
                    time.sleep(0.5)
                    memory = collect(guest, "appterm 30 /boot/UCRASH.ELF /data/kernel.core mem=x0")
                    time.sleep(0.5)
                    results.append((kind, report, memory))
                guest.check("echo still-working", "still-working", 20)
            finally:
                process.kill()
                process.wait()
    for kind, report, memory in results:
        text = "\n".join(report)
        kind_name, fault = KINDS[kind]
        assert f"({kind_name})" in text, (kind, text)
        if fault:
            assert f" {fault} " in text, (kind, text)
        if kind == "write":
            assert " write" in text, text
        frames = [line for line in report if line.startswith("#")]
        assert any(f"panictest_{kind}+" in line for line in frames), (kind, frames)
        assert any("crash_panic_test+" in line for line in frames), (kind, frames)
        loads = [line for line in report if line.startswith("0x") and " file offset=" in line]
        assert len(loads) >= 2, (kind, loads)
        assert any(MARKER in line for line in memory), (kind, memory)
        print(f"{kind}: {kind_name}{' ' + fault if fault else ''}, {len(frames)} named frames, "
              f"{len(loads)} memory regions, marker found at x0")
    print(f"PASS: {len(results)} seeded EL1 panics each left a core that UCRASH.ELF read after a warm reset, "
          f"with the exception class, the probe in a symbolized backtrace, the stack and the memory x0 pointed "
          f"at.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    args = parser.parse_args()
    run(args.kernel.resolve(), args.image.resolve())


if __name__ == "__main__":
    main()
