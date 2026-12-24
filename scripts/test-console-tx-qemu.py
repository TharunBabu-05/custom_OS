"""Check the console transmit ring (kernel plan task 525) in QEMU.

QEMU's PL011 never fills its transmit FIFO, so the test turns on the
ring's diagnostic throttle (uarttx throttle N), which lets only N bytes per
timer tick into the FIFO, like a slow serial line. Then

1. the monitor's help text through the ring matches the unthrottled text;
2. an EL0 program's output arrives through the ring;
3. a kernel stack overflow (kstacktest overflow) prints its FATAL report
   only after everything queued before it, so a panic is never lost.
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
Console = DIAG["Console"]


def boot(kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4", "-m",
            "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel", str(kernel),
            "-append", "ouros.startup=monitor", "-device", "qemu-xhci,id=xhci,p3=0", "-drive",
            f"file={disk},if=none,format=raw,id=fixture", "-device", "usb-storage,bus=xhci.0,drive=fixture"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def lines_until(guest, marker, timeout):
    """Every console line up to and including the first one holding marker."""
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            line = guest.output.get(timeout=max(0, deadline - time.monotonic()))
        except queue.Empty:
            break
        if line is None:
            break
        lines.append(line)
        if marker in line:
            return lines
    raise AssertionError(f"missing {marker!r} after {len(lines)} lines: {lines[-5:]}")


def status(guest):
    line = guest.check("uarttx", "Console TX ring:")
    return {key: int(value) if value.isdigit() else value for key, value in re.findall(r"(\w+)=(\w+)", line)}


def help_text(guest):
    """The whole help text, ended by an echo so the last line is known."""
    guest.send("help")
    guest.send("echo help-text-end")
    lines = lines_until(guest, "help-text-end", 60)
    text = [line for line in lines if "help-text-end" not in line and not line.endswith("> help")]
    assert len(text) > 20 and any("uarttx [throttle" in line for line in text), text[:5]
    return text


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "console-tx.img"
        shutil.copyfile(image, disk)
        check(kernel, disk)


def check(kernel, disk):
    with boot(kernel, disk) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready")
            time.sleep(0.3)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            assert status(guest)["enabled"] == "yes"
            plain = help_text(guest)
            guest.check("uarttx throttle 32", "throttle=32")
            before = status(guest)
            slow = help_text(guest)
            assert slow == plain, (len(plain), len(slow))
            guest.check("storageinit", "/boot", 30)
            guest.send("appterm 10 /boot/HELLO.ELF")
            guest.wait("Hello from an OurOS EL0 application.", 60)
            guest.wait("App resources restored", 60)
            after = status(guest)
            assert after["queued"] > before["queued"] and after["services"] > before["services"], (before, after)
            print(f"PASS: {after['queued'] - before['queued']} bytes went through the ring at 32 bytes per tick; "
                  f"help text ({len(plain)} lines) and EL0 output arrived intact.", flush=True)
            guest.check("uarttx throttle 1", "throttle=1")
            guest.send("help")
            guest.send("kstacktest overflow")
            lines = lines_until(guest, "FATAL: kernel stack overflow", 60)
            text = "\n".join(lines)
            assert plain[-1] in text, lines[-5:]
            assert text.index(plain[-1]) < text.index("FATAL: kernel stack overflow")
            guest.wait("CPU halted", 10)
            print("PASS: the overflow report followed every byte queued before it.", flush=True)
        finally:
            process.kill()
            process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
