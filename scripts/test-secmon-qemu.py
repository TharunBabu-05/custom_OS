"""Runtime security monitor (task 597).

Ordinary work in the EL0 shell (programs, file writes in /data, root reading
the account file, a job-control session, a sandboxed run) raises no alert.
Then SECATK.ELF runs twelve attacks: a network service starting a
shell, a program run from /tmp, a refused privilege escalation, a user
reading the account file, a user writing /boot, removing the audit log,
debugging a foreign process, a port scan, a fork bomb, a user listening on
port 80, a sandbox probe and login guessing. Each raises its rule's alert
exactly once, and the audit log holds the twelve alert records.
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
ATTACKS = ["netshell", "tmpexec", "privesc", "accounts", "bootwrite", "audit", "debug", "portscan", "forkbomb",
           "lowport", "probe", "guess"]
RULES = {"net-shell", "tmp-exec", "priv-escalation", "accounts-read", "boot-write", "audit-tamper",
         "foreign-debug", "port-scan", "fork-bomb", "low-port", "sandbox-probe", "login-guess"}
ORDINARY = ["/boot/SECATK.ELF ordinary", "/boot/PS.ELF -j", "/boot/JOBCHK.ELF",
            "/boot/SANDBOX.ELF -p stdio -u /boot/HELLO.ELF:rx /boot/HELLO.ELF"]


def lines_until(guest, pattern, timeout=120):
    out = []
    while True:
        line = guest.wait(r".*", timeout).string.strip()
        out.append(line)
        if re.search(pattern, line):
            return out


def shell(guest, commands):
    guest.expect("appshell", "OurOS EL0 shell", 30)
    time.sleep(0.5)
    out = []
    for command in commands:
        guest.send(command)
        out += lines_until(guest, r"^child exit=")
        time.sleep(0.3)
    guest.expect("exit", "App resources restored", 30)
    time.sleep(0.3)
    return out


def status(guest, command="secmon"):
    guest.send(command)
    out = lines_until(guest, r"^SECMON (on|off) events=")
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        try:
            out.append(guest.wait(r".*", 0.5).string.strip())
        except RuntimeError:
            break
    return out


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "secmon.img"
        FORMAT(image, disk, 64)
        with GUEST(QEMU, KERNEL, disk, 0, output / "secmon.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            ordinary = shell(guest, ORDINARY)
            quiet = status(guest)
            attacks = shell(guest, [f"/boot/SECATK.ELF {name}" for name in ATTACKS])
            loud = status(guest, "secmon alerts")
            audit = shell(guest, ["/boot/AUDITD.ELF flush", "/boot/AUDITD.ELF dump", "/boot/AUDITD.ELF verify"])
            guest.poweroff()
    assert any("secatk ordinary hello=0" in line for line in ordinary), ordinary
    assert re.search(r"alerts=0$", next(l for l in quiet if l.startswith("SECMON"))), quiet
    counts = {m[1]: int(m[2]) for line in loud for m in [re.match(r"^([a-z-]+)=(\d+)$", line)] if m}
    assert set(counts) == RULES and all(v == 1 for v in counts.values()), (counts, loud, attacks)
    alerts = sum(" alert uid=" in line for line in audit)
    assert alerts == 12, (alerts, audit)
    assert any(line.startswith("PASS: audit chain") for line in audit), audit
    bomb = next(line for line in attacks if line.startswith("secatk forkbomb"))
    print(f"PASS: ordinary work raised no alert; twelve attacks raised one alert each ({', '.join(sorted(RULES))}); "
          f"the audit log holds 12 alert records and its chain verifies ({bomb}).", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/secmon")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
