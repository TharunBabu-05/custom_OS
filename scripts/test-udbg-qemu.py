"""Source-level debugging with udbg (task 605).

Boots the handoff kernel, runs `udbg /boot/DBGDEMO.ELF` in the EL0 shell and
types a fixed session: breakpoints by file and line, `next` over a call and
into a breakpoint inside it, backtraces from the DWARF frame tables, locals of
three functions (an int pair, a pointer, a loop variable, a structure and a
character), a hardware watchpoint on a global that stays armed across
breakpoint stops, and the program's own output at exit. The transcript, with
hexadecimal numbers replaced by ADDR, must equal
tests/fixtures/udbg-session.txt. --update rewrites that file from this run.
"""

import argparse
from pathlib import Path
import queue
import re
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
EXPECTED = ROOT / "tests/fixtures/udbg-session.txt"
SESSION = [
    "break dbgdemo.c:22", "cont", "locals", "next", "print total", "bt",
    "break dbgdemo.c:14", "cont", "next", "bt", "locals", "next", "locals",
    "watch counter", "delete dbgdemo.c:14", "delete dbgdemo.c:22", "cont", "step", "print counter", "unwatch",
    "break dbgdemo.c:35", "cont", "locals", "print letter", "cont",
]


def quiet(guest, seconds=0.8, limit=60):
    """Lines until the console has been silent for `seconds`: the prompt has
    no newline of its own, so a command is typed once output stops."""
    lines, last, deadline = [], time.monotonic(), time.monotonic() + limit
    while time.monotonic() < deadline and time.monotonic() - last < seconds:
        try:
            line = guest.output.get(timeout=0.1)
        except queue.Empty:
            continue
        if line is None:
            raise RuntimeError("QEMU exited during the session")
        lines.append(line)
        last = time.monotonic()
    return lines


def collect(guest, until, seconds):
    lines, deadline = [], time.monotonic() + seconds
    while time.monotonic() < deadline:
        try:
            line = guest.output.get(timeout=0.2)
        except queue.Empty:
            continue
        if line is None:
            raise RuntimeError("QEMU exited during the session")
        lines.append(line)
        if re.search(until, line):
            return lines
    raise RuntimeError(f"Missing {until!r}:\n" + "\n".join(lines[-20:]))


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "udbg.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-m", "512",
                "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel", str(kernel),
                "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        transcript = []
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = DIAG["Console"](process)
            try:
                guest.wait("Kernel monitor ready", 60)
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32", 45)
                guest.check("appshell", "OurOS EL0 shell", 30)
                time.sleep(0.5)
                guest.send("udbg /boot/DBGDEMO.ELF")
                transcript += collect(guest, r"DWARF line, frame and variable information loaded", 30)
                for command in SESSION:
                    transcript += quiet(guest)
                    guest.send(command)
                transcript += collect(guest, r"child exit=0", 60)
            finally:
                process.kill()
                process.wait()
    start = next(i for i, line in enumerate(transcript) if "DWARF line, frame" in line)
    lines = [re.sub(r"0x[0-9a-f]+", "ADDR", line.rstrip()) for line in transcript[start:] if line.strip()]
    return lines


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--update", action="store_true")
    options = parser.parse_args()
    got = run(options.kernel.resolve(), options.image.resolve())
    if options.update:
        EXPECTED.write_text("\n".join(got) + "\n", encoding="utf-8", newline="\n")
        print(f"Updated {EXPECTED}")
    want = EXPECTED.read_text(encoding="utf-8").splitlines()
    if got != want:
        import difflib
        raise SystemExit("FAIL: the udbg session differs from the expected transcript:\n" +
                         "\n".join(difflib.unified_diff(want, got, "expected", "got", lineterm="")))
    print(f"PASS: udbg source-level session ({len(SESSION)} commands, {len(got)} lines) matches "
          f"{EXPECTED.relative_to(ROOT).as_posix()}.", flush=True)
