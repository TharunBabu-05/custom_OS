"""Process checkpoint and restore across a reboot (task 579).

CKCOUNT.ELF counts to 1000 with its count in data, on the stack, in a heap
page and an anonymous mapping, a log file open, a pipe and a timer, then
waits for a line. Ctrl+Z stops it and the shell's `checkpoint PID FILE`
saves it to /data; a counter that also holds a socket is refused with a
clear reason. After powering off and booting again, `restore FILE` starts
the saved process: its wait returns EINTR, it reads a typed line, finds its
memory, pipe, armed timer and file offset intact, and counts on to 2000.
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


def suspend(guest, command):
    guest.send(command)
    guest.wait(r"^ckcount 1000 ready$", 60)
    time.sleep(0.5)
    guest.process.stdin.write(b"\x1a")
    guest.process.stdin.flush()
    return int(guest.wait(r"^job pid=(\d+) stopped$", 20)[1])


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "checkpoint.img"
        FORMAT(image, disk, 64)
        with GUEST(QEMU, KERNEL, disk, 0, output / "checkpoint-save.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            counter = suspend(guest, "/boot/CKCOUNT.ELF")
            saved = guest.expect(f"checkpoint {counter} /data/count.ck",
                                 r"^checkpoint saved pid=(\d+) pages=(\d+) bytes=(\d+)$", 30)
            socket = suspend(guest, "/boot/CKCOUNT.ELF socket")
            refused = guest.expect(f"checkpoint {socket} /data/socket.ck", r"^checkpoint: .*$", 30).string.strip()
            stranger = guest.expect("checkpoint 999 /data/none.ck", r"^checkpoint: .*$", 30).string.strip()
            guest.expect(f"stop {counter}", r"child exit|job|code", 30)
            time.sleep(0.5)
            guest.expect(f"stop {socket}", r"child exit|job|code", 30)
            time.sleep(0.5)
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
        with GUEST(QEMU, KERNEL, disk, 0, output / "checkpoint-restore.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("appshell", "OurOS EL0 shell", 30)
            time.sleep(0.5)
            missing = guest.expect("restore /data/missing.ck", r"^restore: .*$", 30).string.strip()
            time.sleep(0.5)
            guest.send('write /data/bad.ck "not a checkpoint"')
            time.sleep(1.0)
            damaged = guest.expect("restore /data/bad.ck", r"^restore: .*$", 30).string.strip()
            time.sleep(0.5)
            guest.send("restore /data/count.ck")
            time.sleep(2.0)
            guest.send("go")
            done = guest.wait(r"^ckcount done (\d+) line=(\S+) interrupted=(\d+) memory=(\w+) pipe=(\w+) "
                              r"timer=(\w+) file=(\w+)$", 60)
            exit_line = guest.wait(r"^child exit=(\d+)$", 30)
            guest.expect("exit", "App resources restored", 30)
            guest.poweroff()
    assert int(saved[1]) == counter and int(saved[2]) > 0, saved.string
    assert refused == "checkpoint: the process holds a socket, which cannot be saved (descriptor 7)", refused
    assert stranger == "checkpoint: not a job of this shell", stranger
    assert missing.startswith("restore: no such checkpoint"), missing
    assert damaged == "restore: the checkpoint is damaged or does not fit this program", damaged
    assert done.groups() == ("2000", "go", done[3], "ok", "ok", "ok", "ok") and int(done[3]) >= 1, done.string
    assert exit_line[1] == "0", exit_line.string
    print(f"PASS: CKCOUNT stopped at 1000 was checkpointed ({saved[2]} pages, {saved[3]} bytes), a process holding a "
          f"socket was refused, a damaged file was refused, and after a reboot the restored process resumed with its memory, pipe, timer and "
          f"file intact and counted to 2000.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/checkpoint")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
