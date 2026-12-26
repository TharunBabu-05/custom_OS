"""Signal conformance in QEMU (task 576).

In the EL0 shell, SIGCHK.ELF runs 40 cases: SA_SIGINFO handlers and their
siginfo_t (sender, code, fault address, queued value), queued real-time
signals in order through sigqueue with a 32-entry limit, their default
action, taking a pending blocked signal with its siginfo, signals as an
event-set source, the alternate stack and nesting. POSIXCHK's signal
and event-set cases (tasks 548 and 550) must still pass, and the shell must keep working.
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


def collect(guest, until, timeout):
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(1, deadline - time.monotonic()))
        lines.append(line)
        if re.search(until, line):
            return lines
    raise RuntimeError(f"no {until!r}:\n" + "\n".join(lines))


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive",
            f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            guest.send("/boot/SIGCHK.ELF")
            report = collect(guest, r"^child exit=", 60)
            time.sleep(0.5)
            guest.send("/boot/POSIXCHK.ELF signals")
            posix = collect(guest, r"^child exit=", 60)
            time.sleep(0.5)
            guest.send("/boot/POSIXCHK.ELF events")
            events = collect(guest, r"^child exit=", 60)
            time.sleep(0.5)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    text = "\n".join(report)
    failed = [line for line in report if line.startswith("FAIL")]
    assert not failed, "\n".join(failed)
    passed = re.search(r"PASS: sigchk (\d+) signal conformance cases", text)
    assert passed and int(passed[1]) == 40 and "child exit=0" in text, text
    assert len([line for line in report if line.startswith("ok ")]) == 40, text
    assert any("PASS: POSIX signals" in line for line in posix) and "child exit=0" in "\n".join(posix), posix
    assert any("PASS: PASS: event set" in line or "event set" in line for line in events) and \
        "child exit=0" in "\n".join(events), events
    print("PASS: SIGCHK passed 40 signal conformance cases (SA_SIGINFO, queued real-time signals, take, event "
          "sets, alternate stack, nesting) and POSIXCHK's signal and event-set cases still pass.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    args = parser.parse_args()
    run(args.kernel.resolve(), args.image.resolve())


if __name__ == "__main__":
    main()
