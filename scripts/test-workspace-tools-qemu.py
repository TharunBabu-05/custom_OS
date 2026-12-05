"""Exercise the Mini-Script VM and file manager through the OurOS shell."""

import argparse
from pathlib import Path
import runpy
import socket
import tempfile
import threading
import time


ROOT = Path(__file__).resolve().parents[1]
qemu = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))


def keys(guest, sequence):
    for key in sequence:
        guest.process.stdin.write(key)
        guest.process.stdin.flush()
        time.sleep(0.45)


def edit_line(guest, path, source, append=False):
    redirect = ">>" if append else ">"
    guest.check(f"echo '{source}' {redirect} {path}", "child exit=0")


def scripts(guest):
    edit_line(guest, "/tmp/check.ul",
              '(let make (fn (x) (fn (y) (add x y))) (let f (make 40)')
    edit_line(guest, "/tmp/check.ul",
              '(begin (write "/tmp/lua-value" "file-ok") (print (read "/tmp/lua-value"))', append=True)
    edit_line(guest, "/tmp/check.ul",
              '(print (f (get (get (dict "v" (list 2)) "v") 0))))))', append=True)
    guest.send("run /boot/ULUA.ELF /tmp/check.ul")
    guest.wait("file-ok")
    guest.wait("42")
    guest.wait("child exit=0")
    edit_line(guest, "/tmp/branch.ul", '(if 0 (print missing) (print "branch-ok"))')
    guest.check("run /boot/ULUA.ELF /tmp/branch.ul", "branch-ok")
    guest.wait("child exit=0")
    edit_line(guest, "/tmp/overflow.ul", '(add 9223372036854775807 1)')
    guest.check("run /boot/ULUA.ELF /tmp/overflow.ul", "ulua: integer overflow")
    guest.wait("child exit=1")
    edit_line(guest, "/tmp/invalid.ul", '(list 1')
    guest.check("run /boot/ULUA.ELF /tmp/invalid.ul", "expected expression")
    guest.wait("child exit=1")


def tcp(guest):
    sent = b"mini-script-tcp"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(20)
        received = []

        def serve():
            with listener.accept()[0] as conn:
                conn.settimeout(10)
                with conn.makefile("rb") as stream:
                    received.append(stream.read())
                conn.sendall(b"socket-ok")

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        port = listener.getsockname()[1]
        edit_line(guest, "/tmp/socket.ul", f'(print (tcp "10.0.2.2" "{port}" "{sent.decode()}"))')
        guest.check("run -t 20 /boot/ULUA.ELF /tmp/socket.ul", "socket-ok", 25)
        guest.wait("child exit=0")
        thread.join(timeout=5)
        if received != [sent]:
            raise RuntimeError(f"Unexpected script TCP request {received}")


def files(guest):
    for directory in ("/tmp/left", "/tmp/right", "/tmp/archive", "/tmp/launch"):
        guest.check(f"mkdir {directory}", "user:/$")
    guest.check("echo sample > /tmp/left/item", "child exit=0")
    guest.check("echo other > /tmp/left/second", "child exit=0")
    guest.send("run -t 60 /boot/UFM.ELF /tmp/left /tmp/right")
    time.sleep(1)
    keys(guest, (b"h", b"x", b"c", b"z", b"\x1b[B", b"m", b"\t", b"q"))
    guest.wait("child exit=0")
    terminal = "\n".join(guest.recent)
    if "Hex preview" not in terminal or "73 61 6d 70 6c 65" not in terminal:
        raise RuntimeError("File manager did not draw the expected hex preview")
    guest.check("cat /tmp/right/item", "sample")
    guest.check("cat /tmp/right/second", "other")
    guest.check("compress gunzip /tmp/right/item.gz", "sample")
    guest.wait("child exit=0")
    guest.check("mkdir /tmp/archive/sub", "user:/$")
    guest.check("echo archive > /tmp/archive/sub/item", "child exit=0")
    guest.send("run -t 60 /boot/UFM.ELF /tmp/archive /tmp/right")
    time.sleep(1)
    keys(guest, (b"a", b"q"))
    guest.wait("child exit=0")
    guest.check("tar verify /tmp/right/sub.tar.gz", "child exit=0")
    guest.check("cp /boot/HELLO.ELF /tmp/launch/hello.elf", "user:/$")
    guest.check("stat /tmp/launch/hello.elf", "type=file")
    guest.send("run -t 60 /boot/UFM.ELF /tmp/launch /tmp/right")
    time.sleep(1)
    keys(guest, (b"\x1b[C", b"x", b"q"))
    guest.wait("child exit=0")
    transcript = "\n".join(guest.recent)
    if "Hello from an OurOS EL0 application." not in transcript:
        raise RuntimeError(f"ELF launch did not print the expected output:\n{transcript}")


def reflink(guest):
    for directory in ("/data/from", "/data/to"):
        guest.check(f"mkdir {directory}", "user:/$")
    guest.check("echo clone > /data/from/item", "child exit=0")
    guest.send("run -t 60 /boot/UFM.ELF /data/from /data/to")
    time.sleep(1)
    keys(guest, (b"r", b"q"))
    guest.wait("child exit=0")
    guest.check("echo change >> /data/from/item", "child exit=0")
    guest.check("cat /data/from/item", "change")
    guest.check("echo clone > /tmp/original", "child exit=0")
    guest.check("cmp /tmp/original /data/to/item", "child exit=0")
    print("PASS: file manager cloned a writable v6 file and preserved it after the source changed.")


def main(image, kernel, emulator, reflink_only):
    with tempfile.TemporaryDirectory(dir=qemu["OUT"], prefix="workspace-tools-") as directory:
        disk = Path(directory) / "workspace.qcow2"
        with qemu["guest_machine"](emulator, kernel, image, disk, cpus=2) as (guest, mount):
            if reflink_only:
                if "extents v6" not in mount:
                    raise RuntimeError("The reflink test needs a v6 disk image")
                guest.check("datawrite on", "extents v6 writable")
            else:
                qemu["network"](guest)
            guest.check("appshell", "OurOS EL0 shell")
            if reflink_only:
                reflink(guest)
            else:
                scripts(guest)
                tcp(guest)
                print("PASS: Mini-Script closures, tables, branches, file and TCP bindings, and error handling.")
                files(guest)
                guest.check("echo tty-restored", "tty-restored")
                print("PASS: dual-pane navigation, hex preview, copy, move, archives, ELF launch and terminal cleanup.")
            guest.check("exit", "App resources restored")
            guest.check("fileinfo", "Open files: 0/16")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=qemu["OUT"] / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=qemu["QEMU"])
    parser.add_argument("--reflink-only", action="store_true", help="Verify reflink using a writable v6 fixture")
    args = parser.parse_args()
    main(args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.qemu.resolve(strict=True), args.reflink_only)
