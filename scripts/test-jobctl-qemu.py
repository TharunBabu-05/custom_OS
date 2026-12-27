"""Sessions, process groups and the controlling terminal (task 574).

In the EL0 shell, JOBCHK.ELF checks getpgid, getsid, setpgid, setsid,
tcgetpgrp/tcsetpgrp and job info, and SIGTTIN for a background reader that
is handled (EINTR), ignored (EIO) or stopped by default and read again in
the foreground. Then a background job reading the terminal stops with
SIGTTIN, `jobs` shows it stopped, `ps -j` shows the groups, sessions,
limits and CPU times, `fg` gives it the terminal so it reads a typed line,
and `top` shows the group, session and CPU time columns.
"""

import argparse
from pathlib import Path
import re
import runpy
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"


def lines_until(guest, pattern, timeout=120):
    out = []
    while True:
        line = guest.wait(r".*", timeout).string.strip()
        out.append(line)
        if re.search(pattern, line):
            return out


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "jobs.img"
        FORMAT(image, disk, 64)
        with GUEST(QEMU, KERNEL, disk, 0, output / "jobctl.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            guest.send("/boot/JOBCHK.ELF")
            cases = lines_until(guest, r"^child exit=")
            time.sleep(0.5)
            guest.send("bg 120 /boot/JOBCHK.ELF read")
            pid = int(guest.wait(r"^job pid=(\d+)$", 20)[1])
            state = ""
            for _ in range(20):
                time.sleep(0.5)
                guest.send("jobs")
                state = guest.wait(rf"^job pid={pid} (\w+)", 10)[1]
                if state == "stopped":
                    break
            time.sleep(0.3)
            guest.send("/boot/PS.ELF -j")
            table = lines_until(guest, r"^child exit=")
            time.sleep(0.3)
            guest.send(f"fg {pid}")
            time.sleep(1.0)
            guest.send("hello")
            read = guest.wait(r"^jobchk read: (\S+)$", 30)[1]
            time.sleep(0.5)
            guest.send("/boot/TOP.ELF")
            header = guest.wait(r"PID  PPID  PGID  SID  STATE  CPU_MS  PAGES  PROGRAM", 20).string
            time.sleep(1.5)
            guest.send("q")
            guest.wait(r"child exit=0", 20)
            time.sleep(0.3)
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
    assert cases[-1] == "child exit=0" and "PASS: jobchk 14 job control cases." in cases, cases
    assert state == "stopped", state
    rows = {int(m[1]): m for line in table
            for m in [re.match(r"(\d+) (\d+) (\d+) (\d+) (\d+) ([-sgt+]{4}) (\d+) (\d+)( \S+){5} (\S+)$", line)] if m}
    job, shell = rows.get(pid), next((m for m in rows.values() if m[10].upper().endswith("SHELL.ELF")), None)
    assert table[1].startswith("PID PPID PGID SID VT FLAGS USER_MS SYS_MS NOFILE AS CPU NPROC STACK PROGRAM"), table
    assert job and shell, table
    assert int(job[3]) == pid and job[4] == shell[1] and job[6] == "-gt-", (job[0], shell[0])
    assert shell[6] == "sgt-" and shell[3] == shell[1], shell[0]  # ps itself was in the foreground
    assert read == "hello", read
    print(f"PASS: JOBCHK passed 14 cases; a background job reading the terminal stopped with SIGTTIN, ps -j showed it "
          f"in group {job[3]} of the shell's session {shell[4]} with limits and CPU times, fg gave it the terminal "
          f"and it read a typed line, and top shows the group, session and CPU columns.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/jobctl")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
