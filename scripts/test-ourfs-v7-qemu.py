"""Mount a scratch v7 volume, replay a prepared commit, and reopen it."""
import argparse
import hashlib
import re
from pathlib import Path
import runpy
import shutil
import struct
import tempfile

SECTOR, BLOCK = 512, 8
PAYLOAD = b"v7-replayed-payload\n"


def fixture(source, destination, checked=False, pending=True, owners=False):
    shutil.copyfile(source, destination)
    with destination.open("r+b") as disk:
        disk.seek(470)
        first, sectors = struct.unpack("<II", disk.read(8))
        if sectors < 128 * BLOCK:
            raise ValueError("fixture requires a standard OurOS data partition")
        def write(relative, data):
            disk.seek((first + relative)*SECTOR)
            disk.write(data.ljust(SECTOR, b"\0"))

        disk.seek(first*SECTOR)
        disk.write(bytes(sectors*SECTOR))
        # The inode table starts at block 10, after the journal in sectors 8–40.
        inodes = 16 if checked else 4
        bitmap, leaf = 10 + inodes, 11 + inodes
        payload_block = leaf + 1
        features = int(checked) | (2 if checked and owners else 0)
        write(0, struct.pack("<8s8Q", b"OUROSFV7", sectors//BLOCK, 10, bitmap, leaf, inodes, 8, 33, features))
        write(10*BLOCK, struct.pack("<4Q", 2, 1, 0, 0))
        write(11*BLOCK, struct.pack("<4Q", 2, 1, 0, 0) + b"docs")
        write(12*BLOCK, struct.pack("<4Q", 1, 2, len(PAYLOAD), leaf) + b"replay.txt")
        write(bitmap*BLOCK, ((1 << (payload_block+1))-1).to_bytes((payload_block+8)//8,"little"))
        digest = hashlib.sha256(PAYLOAD.ljust(SECTOR*BLOCK, b"\0")).digest() if checked else b""
        write(leaf*BLOCK, struct.pack("<5Q", 0, 1, 0, payload_block, 1)+digest)
        write(payload_block*BLOCK, b"old" if pending else PAYLOAD)
        if not pending:
            return
        payload = PAYLOAD.ljust(SECTOR, b"\0")
        header = struct.pack("<8sQQ", b"OURWAL7\1", 1, first+payload_block*BLOCK).ljust(480, b"\0")
        write(9, payload)
        write(8, header+hashlib.sha256(header+payload).digest())


def run(source, kernel, qemu):
    bench = runpy.run_path(str(Path(__file__).with_name("perf-bench.py")))
    out=bench["OUT"]
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ourfs-v7-", dir=out) as work:
        image, overlay = Path(work)/"v7.img", Path(work)/"guest.qcow2"
        fixture(source,image)
        for reuse in (False, True):
            with bench["guest_machine"](
                qemu, kernel, image, overlay, reuse=reuse, mount_expected="/data: OurFS v7 read-only"
            ) as (guest, _):
                guest.check("datacheck","PASS: OurFS v7 inode reachability")
                guest.check("cat /data/docs/replay.txt", PAYLOAD.decode().strip())
                guest.check("write /data/docs/replay.txt changed","read-only")
                guest.check("cat /data/docs/replay.txt", PAYLOAD.decode().strip())
                guest.check("poweroff","Poweroff: storage synchronized")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("v7 QEMU shutdown failed")
        print("PASS: mounted v7, replayed a durable commit, read through VFS, rejected writes, and reopened.")
        image, overlay = Path(work)/"checked.img", Path(work)/"checked.qcow2"
        fixture(source,image,checked=True,owners=True)
        for reuse in (False, True):
            with bench["guest_machine"](
                qemu, kernel, image, overlay, reuse=reuse, mount_expected="/data: OurFS v7 read-only"
            ) as (guest, _):
                guest.check("datawrite on", "/data: OurFS v7 writable")
                if not reuse:
                    guest.check("cat /data/docs/replay.txt", PAYLOAD.decode().strip())
                    guest.send("write /data/docs/replay.txt original")
                    guest.check("stat /data/docs/replay.txt", "type=file bytes=8")
                    guest.send("reflink /data/docs/replay.txt /data/clone")
                    guest.check("stat /data/clone", "type=file bytes=8")
                    guest.send("snapshot /data/docs /data/checkpoint")
                    guest.check("stat /data/checkpoint/replay.txt", "type=file bytes=8")
                    guest.send("write /data/docs/replay.txt changed")
                    guest.send("mv /data/docs/replay.txt /data/current")
                    guest.send("rmdir /data/docs")
                    guest.check("stat /data/docs", "fs: path not found")
                    for account,uid in (("extentowner",70001),("extentpeer",70002)):
                        guest.send(f"accountadd {account} {uid} 80001 15")
                        guest.send("track-test")
                        guest.check("track-test","Account added.")
                    guest.check("appterm 30 /boot/POSIXCHK.ELF owner","PASS: authenticated owner",40)
                    guest.wait("cleanup=restored")
                guest.check("appshell","OurOS EL0 shell")
                if not reuse:
                    guest.check("snapshot /data/checkpoint /data/secondary && "
                                "cmp /data/checkpoint/replay.txt /data/secondary/replay.txt", "child exit=0")
                compare="cmp /boot/UHTTPD.ELF /data/large.elf"
                if not reuse:
                    compare="cp /boot/UHTTPD.ELF /data/large.elf && " + compare
                guest.check(compare,"child exit=0")
                guest.check("exit","App resources restored")
                size=guest.check("stat /data/large.elf","type=file bytes=")
                if int(re.search(r"bytes=(\d+)",size).group(1))<=32768:
                    raise RuntimeError("v7 fixture did not use multiple extent leaves")
                guest.check("cat /data/clone", "original")
                guest.check("cat /data/checkpoint/replay.txt", "original")
                guest.check("cat /data/secondary/replay.txt", "original")
                guest.check("cat /data/current", "changed")
                guest.check("appterm 30 /boot/POSIXCHK.ELF peer","PASS: non-owner denied",40)
                guest.wait("cleanup=restored")
                guest.check("datacheck", "PASS: OurFS v7 inode reachability")
                guest.check("poweroff", "Poweroff: storage synchronized")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("checked v7 QEMU shutdown failed")
        print("PASS: checked v7 writes, snapshots, reflinks and authenticated ownership across reboot.")


if __name__=="__main__":
    bench = runpy.run_path(str(Path(__file__).with_name("perf-bench.py")))
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image",type=Path)
    parser.add_argument("--kernel",type=Path,default=bench["OUT"]/"kernel.bin")
    parser.add_argument("--qemu",type=Path,default=bench["QEMU"])
    args=parser.parse_args()
    run(args.image.resolve(strict=True),args.kernel.resolve(strict=True),args.qemu.resolve(strict=True))
