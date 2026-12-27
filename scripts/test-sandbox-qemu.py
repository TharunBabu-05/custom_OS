"""Capability sandbox: pledge promises and unveiled paths (task 577).

On an OurFS v7 disk, SANDBOX.ELF unveils /tmp (rwc) and ESCCHK.ELF (rx),
locks the list, pledges stdio,rpath,wpath,cpath for the next exec and runs
ESCCHK.ELF. Work inside /tmp succeeds; every escape attempt (paths outside,
".." walks, a symbolic link out of /tmp, creating links, numbered and
watch descriptors, writing its own image,
spawn/fork/exec, UDP, TCP, ports, environment changes and widening the
locked list) fails with EACCES. Unsandboxed, the same filesystem attempts
succeed. Refusals reach the audit log as unveil and syscall-filter
records, and the audit chain still verifies.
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
SANDBOXED = ("/boot/SANDBOX.ELF -p stdio,rpath,wpath,cpath -u /tmp:rwc -u /boot/ESCCHK.ELF:rx "
             "/boot/ESCCHK.ELF")


def run_one(guest, command, timeout=120):
    guest.send(command)
    out = []
    while True:
        line = guest.wait(r".*", timeout).string.strip()
        out.append(line)
        if re.search(r"^child exit=", line):
            return out


def cases(lines):
    return {m[1]: (int(m[2]), m[3]) for line in lines for m in [re.search(r"case (\S+) got=(-?\d+) (\S+)", line)] if m}


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "sandbox.img"
        FORMAT(image, disk, 64)
        with GUEST(QEMU, KERNEL, disk, 0, output / "sandbox.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            opened = run_one(guest, "/boot/ESCCHK.ELF open")
            boxed = run_one(guest, SANDBOXED)
            bad_rights = run_one(guest, "/boot/SANDBOX.ELF -u /tmp:rq /boot/HELLO.ELF")
            bad_promise = run_one(guest, "/boot/SANDBOX.ELF -p stdio,teleport /boot/HELLO.ELF")
            # Promises without unveil: HELLO only needs stdio.
            hello = run_one(guest, "/boot/SANDBOX.ELF -p stdio /boot/HELLO.ELF")
            run_one(guest, "/boot/AUDITD.ELF flush")
            audit = run_one(guest, "/boot/AUDITD.ELF dump", 60)
            verify = run_one(guest, "/boot/AUDITD.ELF verify", 60)
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
    open_cases, boxed_cases = cases(opened), cases(boxed)
    assert opened[-1] == "child exit=0" and "escchk open passed=19 failed=0" in opened, opened
    assert boxed[-1] == "child exit=0" and any(re.search(r"escchk sandboxed passed=(\d+) failed=0", l) for l in boxed), boxed
    refused = [name for name, (got, _) in boxed_cases.items() if got < 0]
    assert len(refused) == 24 and all(open_cases[n][0] >= 0 for n in refused if n in open_cases), (refused, boxed)
    assert bad_rights[-1] == "child exit=2" and bad_promise[-1] == "child exit=125", (bad_rights, bad_promise)
    assert hello[-1] == "child exit=0", hello
    text = "\n".join(audit)
    unveil = len(re.findall(r" unveil uid=", text))
    filtered = len(re.findall(r" syscall-filter uid=", text))
    assert unveil >= 12 and filtered >= 1, audit
    assert any(l.startswith("PASS: audit chain") for l in verify), verify
    print(f"PASS: unsandboxed, {len(open_cases)} filesystem reaches succeeded; sandboxed, inside work succeeded and "
          f"{len(refused)} escape attempts were refused with EACCES; bad rights and promises were refused; "
          f"{unveil} unveil and {filtered} syscall-filter audit records; the audit chain verifies.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/sandbox")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
