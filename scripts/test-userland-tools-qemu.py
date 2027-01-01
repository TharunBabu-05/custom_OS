#!/usr/bin/env python3
"""Userland tools of plan 622-661 on QEMU: one boot, one section per tool.

Each section writes its fixtures into /tmp from the EL0 shell, runs the tool,
and checks the output lines and the exit status. Host tests cover each
library in depth; this suite proves the programs work on OurOS itself.

    python scripts/test-userland-tools-qemu.py --image IMAGE [--only NAME ...]
"""
import argparse
import hashlib
from pathlib import Path
import runpy
import shutil
import socket
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/handoff-test"
NATIVE = runpy.run_path(str(ROOT / "scripts/test-native-tools.py"))


def run(guest, command, lines=(), status=0, timeout=30):
    """Sends one command and checks its output lines in order and its exit status."""
    guest.send(command)
    for line in lines:
        guest.wait(line, timeout)
    guest.wait(rf"^(child|pipeline) exit={status}$", timeout)


def write(guest, path, lines):
    """Creates a text file from the shell, one echo per line."""
    for i, line in enumerate(lines):
        run(guest, f"echo {line} {'>' if i == 0 else '>>'} {path}")


def check_grep(guest):
    """Task 631: grep on the POSIX regular expression engine.

    The OurOS shell treats a backslash as an escape even inside single
    quotes, so a regular expression backslash is written as two."""
    write(guest, "/tmp/g1", ["'apple pie'", "'Banana split'", "'cherry tart'", "'apple crumble'", "date"])
    write(guest, "/tmp/g2", ["'hello hello'", "'hello world'"])
    run(guest, "grep apple /tmp/g1", [r"^apple pie$", r"^apple crumble$"])
    run(guest, "grep -c apple /tmp/g1", [r"^2$"])
    run(guest, "grep -n an /tmp/g1", [r"^2:Banana split$"])
    run(guest, "grep -i banana /tmp/g1", [r"^Banana split$"])
    run(guest, "grep -v -c a /tmp/g1", [r"^0$"], status=1)
    run(guest, "grep -c -E '^(apple|date)( |$)' /tmp/g1", [r"^3$"])
    run(guest, r"grep 'ch*e[r]\\{2\\}y' /tmp/g1", [r"^cherry tart$"])
    run(guest, "grep -x date /tmp/g1", [r"^date$"])
    run(guest, "grep -q pie /tmp/g1")
    run(guest, "grep zzz /tmp/g1", status=1)
    run(guest, r"grep 'a\\(' /tmp/g1", [r"^grep: unmatched \( or \\\($"], status=2)
    run(guest, "grep -l apple /tmp/g1 /tmp/g2", [r"^/tmp/g1$"])
    run(guest, "grep -c hello /tmp/g1 /tmp/g2", [r"^/tmp/g1:0$", r"^/tmp/g2:2$"])
    run(guest, r"grep '\\(hel*o\\) \\1' /tmp/g2", [r"^hello hello$"])
    run(guest, "cat /tmp/g1 | grep -F 'e c'", [r"^apple crumble$"])
    run(guest, "grep -E -x '[[:alpha:]]+' /tmp/g1", [r"^date$"])
    run(guest, "libcchk", [r"^PASS: libc formatting"])
    for path in ("/tmp/g1", "/tmp/g2"):
        guest.send(f"rm {path}")
    print("PASS: grep with BRE, ERE, fixed strings, back-references, counts, names and exit statuses.", flush=True)


def check_sed(guest):
    """Task 622: sed on files, stdin and in place. Regex backslashes are doubled for the shell."""
    write(guest, "/tmp/s1", ["'one two'", "'three four'", "'five six'"])
    run(guest, "sed 's/o/0/g' /tmp/s1", [r"^0ne tw0$", r"^three f0ur$", r"^five six$"])
    run(guest, "sed -n 2p /tmp/s1", [r"^three four$"])
    run(guest, "sed -n '$=' /tmp/s1", [r"^3$"])
    run(guest, r"sed -E 's/([a-z]+) ([a-z]+)/\\2 \\1/' /tmp/s1", [r"^two one$", r"^four three$"])
    run(guest, "sed '2d;3s/^/> /' /tmp/s1", [r"^one two$", r"^> five six$"])
    run(guest, "sed '1i head' /tmp/s1", [r"^head$", r"^one two$"])
    run(guest, "sed 'y/abc/ABC/;$!d' /tmp/s1", [r"^five six$"])
    run(guest, "cat /tmp/s1 | sed -n '/four/,$p'", [r"^three four$", r"^five six$"])
    run(guest, "sed -n '1!G;h;$p' /tmp/s1", [r"^five six$", r"^three four$", r"^one two$"])
    run(guest, "sed -i s/six/6/ /tmp/s1")
    guest.expect("cat /tmp/s1", r"^five 6$")  # a shell builtin: no exit line
    run(guest, r"sed ':a;N;$!ba;s/\\n/,/g' /tmp/s1", [r"^one two,three four,five 6$"])
    run(guest, "sed k /tmp/s1", [r"^sed: unknown command at char 1$"], status=1)
    run(guest, "sed p /tmp/none", [r"^sed: /tmp/none: cannot open$"], status=2)
    guest.send("rm /tmp/s1")
    print("PASS: sed substitution, addresses, ranges, hold space, branches, -n, -E, -i and errors.", flush=True)


def check_shell_utilities(guest):
    """Task 624: printf, seq, yes, tee and xargs. Backslashes are doubled for the shell."""
    run(guest, r"printf '%s=%d\\n' x 42", [r"^x=42$"])
    run(guest, r"printf '%5.2f|%x %o|%-3s|\\n' 3.14159 255 8 ab", [r"^ 3\.14\|ff 10\|ab \|$"])
    guest.send("printf '%s,' a b c")  # no final newline: the exit line follows on the same line
    guest.wait(r"^a,b,c,child exit=0$")
    run(guest, r"printf '%d\\n' zz", [r"^printf: zz: invalid number$", r"^0$"], status=1)
    run(guest, "seq 3", [r"^1$", r"^2$", r"^3$"])
    run(guest, "seq -w 8 10", [r"^08$", r"^09$", r"^10$"])
    run(guest, "seq -s , 1 2 7", [r"^1,3,5,7$"])
    run(guest, "seq 1 0 3", [r"^seq: invalid operand or zero increment$"], status=1)
    # head drains a pipe on purpose, so yes stops only when its reader exits,
    # as sed q does. OurOS then reports the producer's failed write as 74.
    run(guest, "yes | sed 2q", [r"^y$", r"^y$"], status=74)
    run(guest, "yes ok | sed 1q", [r"^ok$"], status=74)
    run(guest, "echo a b c | tee /tmp/t1", [r"^a b c$"])
    run(guest, "echo d | tee -a /tmp/t1", [r"^d$"])
    run(guest, "wc -l /tmp/t1", [r"^2$"])
    # A pipeline stage cannot start programs on OurOS, so xargs reads a file.
    run(guest, "echo one two three > /tmp/xa")
    run(guest, r"printf 'a\\nb\\n' > /tmp/xb")
    run(guest, "xargs echo < /tmp/xa", [r"^one two three$"])
    run(guest, "xargs -n 1 echo < /tmp/xa", [r"^one$", r"^two$", r"^three$"])
    run(guest, "xargs -I X echo item-X < /tmp/xb", [r"^item-a$", r"^item-b$"])
    run(guest, "xargs nosuch < /tmp/xa", [r"^xargs: /boot/NOSUCH\.ELF: no such program$"], status=127)
    run(guest, "echo x | xargs echo", [r"^xargs: /boot/ECHO\.ELF: cannot start it here"], status=126)
    for path in ("/tmp/t1", "/tmp/xa", "/tmp/xb"):
        guest.send(f"rm {path}")
    print("PASS: printf conversions, seq widths and separators, yes, tee -a and xargs batching and -I.", flush=True)


SECTIONS = {"grep": check_grep, "sed": check_sed, "utilities": check_shell_utilities}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--image", type=Path, required=True, help="a boot image built with the current apps")
    parser.add_argument("--kernel", type=Path, default=BUILD / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=ROOT / ".dist/qemu/qemu-system-aarch64.exe")
    parser.add_argument("--only", action="append", choices=sorted(SECTIONS), help="run only these sections")
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").digest()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    BUILD.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="userland-tools-", dir=BUILD) as temp:
        scratch = Path(temp) / "scratch.img"
        shutil.copyfile(image, scratch)
        log = BUILD / "userland-tools.log"
        with NATIVE["Guest"](args.qemu.resolve(strict=True), args.kernel.resolve(strict=True), scratch, port,
                             log) as guest:
            guest.boot()
            guest.shell()
            for name in args.only or SECTIONS:
                SECTIONS[name](guest)
            guest.monitor()
            guest.expect("poweroff", "Poweroff: storage synchronized and idle")
            if guest.process.wait(timeout=10):
                raise RuntimeError("QEMU did not exit cleanly")
    with image.open("rb") as source:
        if hashlib.file_digest(source, "sha256").digest() != before:
            raise RuntimeError("The source image changed")


if __name__ == "__main__":
    main()
