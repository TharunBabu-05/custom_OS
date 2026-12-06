"""Mount a scratch v7 volume, replay a prepared commit, and reopen it."""
import argparse
import hashlib
from pathlib import Path
import runpy
import shutil
import struct
import tempfile

bench = runpy.run_path(str(Path(__file__).with_name("perf-bench.py")))
SECTOR, BLOCK = 512, 8
PAYLOAD = b"v7-replayed-payload\n"


def fixture(source, destination):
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
        # Blocks 10-13 hold inodes, block 14 is the bitmap, and block 15
        # is the first extent leaf. The reserved journal is at sectors 8-40.
        write(0, struct.pack("<8s7Q", b"OUROSFV7", sectors//BLOCK, 10, 14, 15, 4, 8, 33))
        write(10*BLOCK, struct.pack("<4Q", 2, 1, 0, 0))
        write(11*BLOCK, struct.pack("<4Q", 2, 1, 0, 0) + b"docs")
        write(12*BLOCK, struct.pack("<4Q", 1, 2, len(PAYLOAD), 15) + b"replay.txt")
        write(14*BLOCK, b"\xff\xff\x01")
        write(15*BLOCK, struct.pack("<5Q", 0, 1, 0, 16, 1))
        write(16*BLOCK, b"old")
        payload = PAYLOAD.ljust(SECTOR, b"\0")
        header = struct.pack("<8sQQ", b"OURWAL7\1", 1, first+16*BLOCK).ljust(480, b"\0")
        write(9, payload)
        write(8, header+hashlib.sha256(header+payload).digest())


def run(source, kernel, qemu):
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


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image",type=Path)
    parser.add_argument("--kernel",type=Path,default=bench["OUT"]/"kernel.bin")
    parser.add_argument("--qemu",type=Path,default=bench["QEMU"])
    args=parser.parse_args()
    run(args.image.resolve(strict=True),args.kernel.resolve(strict=True),args.qemu.resolve(strict=True))
