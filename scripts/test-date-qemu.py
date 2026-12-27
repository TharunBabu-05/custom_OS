"""Local time across DST changes in QEMU (task 591).

The monitor sets UTC to 30 s before the 2026 US spring-forward change. In
the EL0 shell, with TZ=America/New_York, `date` reads 01:59 EST before
07:00 UTC and 03:00 EDT after it. Fixed instants (-d) and local times read
through mktime (-l) then cover the autumn repeated hour, the skipped spring
hour, the EU and Sydney changes, a half-hour zone, a POSIX TZ rule string
and -u.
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
DATE = "/boot/DATE.ELF"
FORMAT = "+%FT%T%z%Z"
# (TZ, arguments, expected output)
CASES = [
    ("America/New_York", "-d 1772953199", "2026-03-08T01:59:59-0500EST"),
    ("America/New_York", "-d 1772953200", "2026-03-08T03:00:00-0400EDT"),
    ("America/New_York", "-d 1793511000", "2026-11-01T01:30:00-0400EDT"),
    ("America/New_York", "-d 1793514600", "2026-11-01T01:30:00-0500EST"),
    # 02:30 on 2026-03-08 never happens in New York: mktime moves it on an hour.
    ("America/New_York", "-l 2026-03-08T02:30:00", "2026-03-08T03:30:00-0400EDT"),
    ("America/New_York", "-l 2026-07-01T08:00:00", "2026-07-01T08:00:00-0400EDT"),
    ("Europe/Berlin", "-d 1774745999", "2026-03-29T01:59:59+0100CET"),
    ("Europe/Berlin", "-d 1774746000", "2026-03-29T03:00:00+0200CEST"),
    ("Australia/Sydney", "-d 1775318399", "2026-04-05T02:59:59+1100AEDT"),
    ("Australia/Sydney", "-d 1775318400", "2026-04-05T02:00:00+1000AEST"),
    ("Asia/Kolkata", "-d 1782907200", "2026-07-01T17:30:00+0530IST"),
    ("CET-1CEST,M3.5.0,M10.5.0/3", "-d 1782907200", "2026-07-01T14:00:00+0200CEST"),
    ("America/New_York", "-u -d 1782907200", "2026-07-01T12:00:00+0000UTC"),
]


def date_line(guest, arguments, timeout=20):
    """Run DATE.ELF once and return its output line.

    The shell echoes the command; a byte lost while typing changes that
    echo (CI once dropped the leading "/"), so a mangled echo is retried
    instead of being mistaken for the result."""
    command = f"{DATE} {arguments} {FORMAT}"
    for _ in range(3):
        guest.send(command)
        echoed, result = False, None
        while True:
            line = guest.wait("", timeout).strip()
            if line.startswith("child exit=") or "program not found" in line or "launch/wait failed" in line:
                break
            if "DATE.ELF" in line or line.startswith("user:"):
                echoed = echoed or line.endswith(command)
            elif re.search(r"\d{4}-\d\d-\d\dT|date:", line):
                result = line
        if echoed and result:
            time.sleep(0.3)
            return result
        time.sleep(0.5)
    raise RuntimeError(f"DATE.ELF {arguments} never ran as typed")


def set_tz(guest, tz):
    """Set TZ and read it back: a byte lost while typing must not pass as set.

    The echoed command line already contains whatever marker an echo would
    print, so the value is read back with ENV.ELF instead."""
    for _ in range(3):
        guest.send(f"setenv TZ {tz}")
        time.sleep(0.3)
        guest.send("/boot/ENV.ELF TZ")
        while True:
            line = guest.wait("", 20).strip()
            if line == tz:
                guest.wait("child exit=", 20)
                time.sleep(0.3)
                return
            if line.startswith("child exit=") or "variable unavailable" in line:
                break
        time.sleep(0.5)
    raise RuntimeError(f"TZ={tz} could not be set")


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive",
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
            guest.check("utc set 2026-03-08T06:59:30Z", "source=operator")
            set_at = time.monotonic()
            guest.check("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            set_tz(guest, "America/New_York")
            before = date_line(guest, "")
            assert time.monotonic() - set_at < 28, "too slow to read the time before the change"
            time.sleep(max(0, set_at + 33 - time.monotonic()))
            after = date_line(guest, "")
            results.append(("live before 07:00Z", before))
            results.append(("live after 07:00Z", after))
            zone = "America/New_York"
            for tz, arguments, expected in CASES:
                if tz != zone:
                    set_tz(guest, tz)
                    zone = tz
                results.append((expected, date_line(guest, arguments)))
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    live_before, live_after = results[0][1], results[1][1]
    assert re.fullmatch(r"2026-03-08T01:59:[3-5]\d-0500EST", live_before), live_before
    assert re.fullmatch(r"2026-03-08T03:00:\d\d-0400EDT", live_after), live_after
    for expected, got in results[2:]:
        assert got == expected, (expected, got)
    print(f"PASS: date read {live_before} and then {live_after} across the live US change, and "
          f"{len(CASES)} fixed instants and local times across the US, EU and Sydney changes, a half-hour zone, "
          f"a POSIX rule and -u matched.", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("image", nargs="?", default=str(ROOT / "build/ci-fixture/work.img"))
    parser.add_argument("--kernel", default=str(ROOT / "build/handoff-test/kernel.bin"))
    args = parser.parse_args()
    run(Path(args.kernel), Path(args.image))


if __name__ == "__main__":
    main()
