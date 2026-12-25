"""Mount a scratch v7 volume, replay a prepared commit, test tree/inode/snapshot scaling and repair, and reopen it."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time

SECTOR, BLOCK = 512, 8
PAYLOAD = b"v7-replayed-payload\n"


def fixture(source, destination, checked=False, pending=True, owners=False):
    shutil.copyfile(source, destination)
    with destination.open("r+b") as disk:
        disk.seek(470)
        first, sectors = struct_unpack("<II", disk.read(8))
        if sectors < 128 * BLOCK:
            raise ValueError("fixture requires a standard OurOS data partition")
        def write(relative, data):
            disk.seek((first + relative)*SECTOR)
            disk.write(data.ljust(SECTOR, b"\0"))

        disk.seek(first*SECTOR)
        disk.write(bytes(sectors*SECTOR))
        # The inode table starts at block 10, after the journal in sectors 8-40.
        inodes = 16 if checked else 4
        bitmap, leaf = 10 + inodes, 11 + inodes
        payload_block = leaf + 1
        features = int(checked) | (2 if checked and owners else 0)
        write(0, struct_pack("<8s8Q", b"OUROSFV7", sectors//BLOCK, 10, bitmap, leaf, inodes, 8, 33, features))
        write(10*BLOCK, struct_pack("<4Q", 2, 1, 0, 0))
        write(11*BLOCK, struct_pack("<4Q", 2, 1, 0, 0) + b"docs")
        write(12*BLOCK, struct_pack("<4Q", 1, 2, len(PAYLOAD), leaf) + b"replay.txt")
        write(bitmap*BLOCK, ((1 << (payload_block+1))-1).to_bytes((payload_block+8)//8,"little"))
        digest = hashlib.sha256(PAYLOAD.ljust(SECTOR*BLOCK, b"\0")).digest() if checked else b""
        write(leaf*BLOCK, struct_pack("<5Q", 0, 1, 0, payload_block, 1)+digest)
        write(payload_block*BLOCK, b"old" if pending else PAYLOAD)
        if not pending:
            return
        payload = PAYLOAD.ljust(SECTOR, b"\0")
        header = struct_pack("<8sQQ", b"OURWAL7\1", 1, first+payload_block*BLOCK).ljust(480, b"\0")
        write(9, payload)
        write(8, header+hashlib.sha256(header+payload).digest())


import struct


def struct_pack(fmt, *args):
    return struct.pack(fmt, *args)


def struct_unpack(fmt, data):
    return struct.unpack(fmt, data)


def inject_staging_power_cut(image):
    """Simulate a mid-snapshot crash with detached staged inodes and a dirty bitmap bit."""
    with image.open("r+b") as disk:
        disk.seek(470)
        first, sectors = struct.unpack("<II", disk.read(8))
        disk.seek(first * SECTOR)
        super_sec = disk.read(SECTOR)
        magic, blocks, inodes, bitmap, data, base_inodes, journal, log_sec, features = struct.unpack("<8s8Q", super_sec[:72])
        if magic != b"OUROSFV7":
            raise RuntimeError("Expected OUROSFV7 partition")

        def read_sec(rel):
            disk.seek((first + rel) * SECTOR)
            return bytearray(disk.read(SECTOR))

        def write_sec(rel, buf):
            disk.seek((first + rel) * SECTOR)
            disk.write(buf.ljust(SECTOR, b"\0"))

        root = read_sec(inodes * BLOCK)
        ext_blocks = struct.unpack_from("<Q", root, 160)[0]
        if ext_blocks == 0 or ext_blocks > 42:
            raise RuntimeError(f"Expected direct inode expansion before power-cut test, got ext_blocks={ext_blocks}")

        def inode_rel(num):
            if num <= base_inodes:
                return (inodes + num - 1) * BLOCK
            rel = num - 1 - base_inodes
            slot, sec = rel // 8, rel % 8
            ext_blk = struct.unpack_from("<Q", root, 176 + slot * 8)[0]
            return ext_blk * BLOCK + sec

        total = base_inodes + ext_blocks * 8
        free_ids = []
        clone_info = None
        for num in range(2, total + 1):
            sec = read_sec(inode_rel(num))
            kind = struct.unpack_from("<Q", sec, 0)[0]
            if kind == 0:
                free_ids.append(num)
            elif kind == 1 and sec[32:38] == b"clone\0":
                clone_info = (struct.unpack_from("<Q", sec, 16)[0], struct.unpack_from("<Q", sec, 24)[0])
        if len(free_ids) < 2 or clone_info is None:
            raise RuntimeError(f"Need >=2 free slots and /clone for staging injection (free={len(free_ids)})")

        s_root, s_file = free_ids[0], free_ids[1]
        staged_dir = bytearray(SECTOR)
        struct.pack_into("<4Q", staged_dir, 0, 4, 0, 0, 0)
        staged_dir[32:41] = b"cut_snap\0"
        struct.pack_into("<3Q", staged_dir, 120, 2, 1, total + 1)
        write_sec(inode_rel(s_root), staged_dir)

        staged_file = bytearray(SECTOR)
        struct.pack_into("<4Q", staged_file, 0, 3, s_root, clone_info[0], clone_info[1])
        staged_file[32:37] = b"item\0"
        struct.pack_into("<Q", staged_file, 120, 3)
        write_sec(inode_rel(s_file), staged_file)

        struct.pack_into("<4Q", root, 128, s_root, 1, 2, 0)
        write_sec(inodes * BLOCK, root)

        # Flip the last valid data block bit in the bitmap so repair also fixes bitmap_fixed >= 1.
        last_blk = blocks - 1
        b_sec_rel = bitmap * BLOCK + (last_blk // 8) // SECTOR
        b_sec = read_sec(b_sec_rel)
        b_sec[(last_blk // 8) % SECTOR] ^= 1 << (last_blk % 8)
        write_sec(b_sec_rel, b_sec)

        return {
            "volume_lba": first,
            "journal_lba": first + journal,
            "journal_sectors": log_sec,
            "home_first_lba": first + min(inodes, bitmap) * BLOCK,
            "home_sectors": blocks * BLOCK - min(inodes, bitmap) * BLOCK,
            "total_inodes": total,
        }


def run(source, kernel, qemu):
    bench = runpy.run_path(str(Path(__file__).with_name("perf-bench.py")))
    out = bench["OUT"]
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ourfs-v7-", dir=out) as work:
        image, overlay = Path(work)/"v7.img", Path(work)/"guest.qcow2"
        fixture(source, image)
        for reuse in (False, True):
            with bench["guest_machine"](
                qemu, kernel, image, overlay, reuse=reuse, mount_expected="/data: OurFS v7 read-only"
            ) as (guest, _):
                guest.check("datacheck", "PASS: OurFS v7 inode reachability")
                guest.check("cat /data/docs/replay.txt", PAYLOAD.decode().strip())
                guest.check("write /data/docs/replay.txt changed", "read-only")
                guest.check("cat /data/docs/replay.txt", PAYLOAD.decode().strip())
                guest.check("poweroff", "Poweroff: storage synchronized")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("v7 QEMU shutdown failed")
        print("PASS: mounted v7, replayed a durable commit, read through VFS, rejected writes, and reopened.")

        image, overlay = Path(work)/"checked.img", Path(work)/"checked.qcow2"
        fixture(source, image, checked=True, owners=True)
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
                    for account, uid in (("extentowner", 70001), ("extentpeer", 70002)):
                        guest.send(f"accountadd {account} {uid} 80001 15")
                        guest.send("track-test")
                        guest.check("track-test", "Account added.")
                    guest.check("appterm 30 /boot/POSIXCHK.ELF owner", "PASS: authenticated owner", 40)
                    guest.wait("cleanup=restored")
                    guest.send("mkdir /data/tree")
                    guest.send("write /data/tree/f0 tree-head")
                    for idx in range(1, 22):
                        guest.send(f"touch /data/tree/f{idx}")
                    guest.send("write /data/tree/f22 tree-tail")
                    guest.check("stat /data/tree/f22", "type=file bytes=9")
                guest.check("appshell", "OurOS EL0 shell")
                def sh(cmd, marker, timeout=20):
                    time.sleep(0.4)
                    line = guest.check(cmd, marker, timeout)
                    if line.startswith("user:"):
                        line = guest.wait(marker, timeout)
                    return line
                if not reuse:
                    sh("snapshot /data/checkpoint /data/secondary && echo sec-snap-ok", "sec-snap-ok")
                    sh("cmp /data/checkpoint/replay.txt /data/secondary/replay.txt && echo sec-cmp-ok", "sec-cmp-ok")
                    sh("snapshot /data/tree /data/tree_snap && echo tree-snap-ok", "tree-snap-ok", 45)
                    sh("cmp /data/tree/f0 /data/tree_snap/f0 && echo cmp0-ok", "cmp0-ok")
                    sh("cmp /data/tree/f22 /data/tree_snap/f22 && echo cmp22-ok", "cmp22-ok")
                    sh("cp /boot/UHTTPD.ELF /data/large.elf && echo large-cp-ok", "large-cp-ok", 45)
                    # Release two non-tail inodes for the later synthetic
                    # staging transaction, while retaining their snapshots.
                    sh("rm /data/tree/f1 && rm /data/tree/f2 && echo cut-space-ok", "cut-space-ok")
                    sh("cat /data/tree_snap/f1 && echo snapshot-retained", "snapshot-retained")
                sh("cmp /boot/UHTTPD.ELF /data/large.elf && echo large-cmp-ok", "large-cmp-ok", 45)
                sh("exit", "App resources restored")
                size = guest.check("stat /data/large.elf", "type=file bytes=")
                if int(re.search(r"bytes=(\d+)", size).group(1)) <= 32768:
                    raise RuntimeError("v7 fixture did not use multiple extent leaves")
                info_line = guest.check("datainfo", "inodes=")
                inodes_now = int(re.search(r"inodes=(\d+)", info_line).group(1))
                if inodes_now <= 16:
                    raise RuntimeError(f"Expected expanded v7 inode table > 16, got {inodes_now}")
                guest.check("cat /data/clone", "original")
                guest.check("cat /data/checkpoint/replay.txt", "original")
                guest.check("cat /data/secondary/replay.txt", "original")
                guest.check("cat /data/tree_snap/f0", "tree-head")
                guest.check("cat /data/tree_snap/f22", "tree-tail")
                guest.check("cat /data/current", "changed")
                guest.check("appterm 30 /boot/POSIXCHK.ELF peer", "PASS: non-owner denied", 40)
                guest.wait("cleanup=restored")
                guest.check("datacheck", "PASS: OurFS v7 inode reachability")
                guest.check("poweroff", "Poweroff: storage synchronized")
                if guest.process.wait(timeout=10):
                    raise RuntimeError("checked v7 QEMU shutdown failed")
        print("PASS: checked v7 indexed trees, dynamic inode growth, multi-tx snapshots, reflinks and ownership across reboot.")

        # Test offline fsck-v7 --repair and live QEMU monitor datarepair on a simulated mid-snapshot power cut.
        qemu_img = qemu.with_name("qemu-img.exe" if qemu.suffix == ".exe" else "qemu-img")
        cut_img = Path(work)/"cut.img"
        offline_img = Path(work)/"offline.img"
        subprocess.run([qemu_img, "convert", "-f", "qcow2", "-O", "raw", str(overlay), str(cut_img)], check=True)
        geom = inject_staging_power_cut(cut_img)
        shutil.copyfile(cut_img, offline_img)

        fsck_script = Path(__file__).with_name("fsck-v7.ps1")
        common = [
            "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(fsck_script),
            "-Image", str(offline_img),
            "-JournalLba", str(geom["journal_lba"]),
            "-HomeFirstLba", str(geom["home_first_lba"]),
            "-HomeSectors", str(geom["home_sectors"]),
            "-JournalSectors", str(geom["journal_sectors"]),
            "-VolumeLba", str(geom["volume_lba"]),
        ]
        if compiler := os.environ.get("OUROS_HOST_CC"):
            common.extend(["-HostCompiler", compiler])
        repaired_out = subprocess.check_output(common + ["-Repair"], text=True)
        if "staging_reclaimed=2" not in repaired_out or "bitmap_fixed=1" not in repaired_out:
            raise RuntimeError(f"Unexpected fsck-v7 --repair output: {repaired_out}")
        verified_out = subprocess.check_output(common, text=True)
        if "Volume inode reachability, extent ownership and allocation bitmap verified." not in verified_out:
            raise RuntimeError(f"fsck-v7 verification failed after repair: {verified_out}")
        print("PASS: fsck-v7 --repair recovered interrupted staging and bitmap state offline.")

        cut_overlay = Path(work)/"cut.qcow2"
        with bench["guest_machine"](
            qemu, kernel, cut_img, cut_overlay, reuse=False, mount_expected="Data mount failed: corrupt"
        ) as (guest, _):
            rep_line = guest.check("datarepair", "PASS: OurFS v7 repaired")
            if "staging_reclaimed=2" not in rep_line or "bitmap_fixed=1" not in rep_line:
                raise RuntimeError(f"Unexpected datarepair output: {rep_line}")
            guest.check("datainit", "/data: OurFS v7 read-only", 180)
            guest.check("datacheck", "PASS: OurFS v7 inode reachability")
            guest.check("cat /data/clone", "original")
            guest.check("cat /data/tree_snap/f0", "tree-head")
            guest.check("cat /data/tree_snap/f22", "tree-tail")
            guest.check("stat /data/cut_snap", "fs: path not found")
            guest.check("poweroff", "Poweroff: storage synchronized")
            if guest.process.wait(timeout=10):
                raise RuntimeError("repaired v7 QEMU shutdown failed")
        print("PASS: QEMU monitor datarepair recovered interrupted snapshot staging and remounted /data cleanly.")


if __name__ == "__main__":
    bench = runpy.run_path(str(Path(__file__).with_name("perf-bench.py")))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=bench["OUT"]/"kernel.bin")
    parser.add_argument("--qemu", type=Path, default=bench["QEMU"])
    args = parser.parse_args()
    run(args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.qemu.resolve(strict=True))
