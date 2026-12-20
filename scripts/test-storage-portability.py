"""Build small GPT, ext4 and exFAT qualification fixtures and compare guest reads."""
import argparse
import hashlib
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import socket
import re
import tempfile
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]
PROOF = b"storage-proof\n"
PART = uuid.UUID("1d2c3b4a-1122-3344-8899-aabbccddeeff")


def gpt_regions(blocks, part, region, data_type, overlap=False):
    mbr = bytearray(512)
    mbr[510:512] = b"\x55\xaa"
    struct.pack_into("<B3xII", mbr, 450, 0xEE, 1, blocks-1)
    yield 0, mbr
    entries = bytearray(32 * 512)
    struct.pack_into("<16s16sQQ", entries, 0, data_type.bytes_le, part.bytes_le, *region)
    if overlap:
        struct.pack_into("<16s16sQQ", entries, 128, data_type.bytes_le, uuid.UUID(int=7).bytes_le, 75, 90)
    for current, peer, array in ((1, blocks-1, 2), (blocks-1, 1, blocks-33)):
        yield array*512, entries
        header = bytearray(92)
        struct.pack_into("<8sIIIIQQQQ16sQIII", header, 0, b"EFI PART", 0x10000, 92, 0, 0,
                         current, peer, 34, blocks-34, uuid.UUID(int=5).bytes_le, array, 128, 128,
                         zlib.crc32(entries))
        struct.pack_into("<I", header, 16, zlib.crc32(header))
        yield current*512, header


def gpt(part=PART, overlap=False):
    blocks = 256
    disk = bytearray(blocks * 512)
    data_type = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
    for at, data in gpt_regions(blocks, part, (40, 80), data_type, overlap):
        disk[at:at+len(data)] = data
    return disk


def ext4():
    size = 1024
    disk = bytearray(64 * size)
    sb = memoryview(disk)[1024:2048]
    struct.pack_into("<5I", sb, 0, 16, 64, 0, 55, 5)
    struct.pack_into("<6I", sb, 20, 1, 0, 0, 64, 64, 16)
    struct.pack_into("<HH", sb, 56, 0xEF53, 1)
    struct.pack_into("<I", sb, 76, 1)
    struct.pack_into("<IHHIII", sb, 84, 11, 128, 0, 0, 0x42, 0)
    struct.pack_into("<IIIHHH", disk, 2048, 3, 4, 5, 55, 5, 1)
    disk[3*size]=0xff
    disk[4*size:4*size+2]=b"\xff\x07"
    for index, mode, bytes_, block in ((2, 0x41ED, size, 7), (11, 0x81A4, len(PROOF), 8)):
        off = 5*size+(index-1)*128
        struct.pack_into("<HI", disk, off+2, 0, bytes_)
        struct.pack_into("<H", disk, off, mode)
        struct.pack_into("<HII", disk, off+26, 2 if index==2 else 1, 2, 0x80000)
        struct.pack_into("<HHHHI", disk, off+40, 0xF30A, 1, 4, 0, 0)
        struct.pack_into("<IHHI", disk, off+52, 0, 1, 0, block)
    at = 7*size
    for ino, length, label, kind in ((2, 12, b".", 2), (2, 12, b"..", 2), (11, size-24, b"hello.txt", 1)):
        struct.pack_into("<IHBB", disk, at, ino, length, len(label), kind)
        disk[at+8:at+8+len(label)] = label
        at += length
    disk[8*size:8*size+len(PROOF)] = PROOF
    return disk


def rotate_sum(data, bits, skip=()):
    result = 0
    for i, value in enumerate(data):
        if i not in skip:
            result = (((result & 1) << (bits-1)) | (result >> 1)) + value
            result &= (1 << bits)-1
    return result


def exfat():
    disk = bytearray(128*512)
    disk[0:11] = b"\xeb\x76\x90EXFAT   "
    struct.pack_into("<QQIIIIIIHHBBBB", disk, 64, 0, 128, 24, 1, 25, 103, 2, 123, 0x100, 0, 9, 0, 1, 0x80)
    disk[510:512] = b"\x55\xaa"
    for i in range(1, 9):
        struct.pack_into("<I", disk, i*512+508, 0xAA550000)
    checksum = rotate_sum(disk[:11*512], 32, (106, 107, 112))
    disk[11*512:12*512] = struct.pack("<I", checksum)*128
    disk[12*512:24*512] = disk[:12*512]
    struct.pack_into("<6I", disk, 24*512, 0xfffffff8, *([0xffffffff]*5))
    bitmap_at, upcase_at = 25*512, 25*512+32
    disk[bitmap_at]=0x81
    struct.pack_into("<IQ",disk,bitmap_at+20,4,13)
    disk[27*512]=15
    upcase = struct.pack("<30H",0xffff,97,*range(65,91),0xffff,65536-123)
    disk[upcase_at]=0x82
    struct.pack_into("<I",disk,upcase_at+4,rotate_sum(upcase,32))
    struct.pack_into("<IQ",disk,upcase_at+20,5,len(upcase))
    disk[28*512:28*512+len(upcase)]=upcase
    entries = bytearray(96)
    entries[0:2] = b"\x85\x02"
    entries[32:36] = b"\xc0\x03\0\x09"
    struct.pack_into("<H",entries,36,rotate_sum("HELLO.TXT".encode("utf-16-le"),16))
    struct.pack_into("<Q", entries, 40, len(PROOF))
    struct.pack_into("<IQ", entries, 52, 3, len(PROOF))
    entries[64] = 0xC1
    entries[66:84] = "hello.txt".encode("utf-16-le")
    struct.pack_into("<H", entries, 2, rotate_sum(entries, 16, (2, 3)))
    disk[25*512+64:25*512+160] = entries
    disk[26*512:26*512+len(PROOF)] = PROOF
    return disk


def checks(directory, compiler, qemu):
    primary, peer, backup, invalid, overlap = gpt(), gpt(uuid.UUID(int=9)), gpt(), gpt(), gpt(overlap=True)
    backup[512+16] ^= 1
    invalid[1024] ^= 1
    invalid[-33*512] ^= 1
    mbr = bytearray(128*512)
    struct.pack_into("<I", mbr, 440, 0x1234abcd)
    struct.pack_into("<B3xII", mbr, 450, 0x0C, 32, 64)
    mbr[510:512] = b"\x55\xaa"
    paths = []
    for label, data in zip(("gpt", "peer", "backup", "bad-crc", "overlap", "mbr", "ext4", "exfat"),
                           (primary, peer, backup, invalid, overlap, mbr, ext4(), exfat())):
        file = directory / f"{label}.img"
        file.write_bytes(data)
        paths.append(file)
    native = directory / "storage-host.exe"
    subprocess.run([compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                    "tests/storage_portability_host.c", "filesystem/foreign_fs.c",
                    "drivers/storage/partition.c", "drivers/storage/block.c", "-o", native], cwd=ROOT, check=True)
    before = [hashlib.sha256(p.read_bytes()).digest() for p in paths]
    subprocess.run([native, *paths], check=True)
    if qemu:
        helpers = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
        kernel = ROOT / "build/handoff-test/kernel.elf"
        for path in paths[-2:]:
            drive = ["-drive", f"file={path},if=none,format=raw,id=data", "-device", "nvme,serial=foreign,drive=data"]
            with helpers["session"](kernel, drive) as guest:
                helpers["timer"](guest)
                name = "ext4" if path.stem == "ext4" else "exFAT"
                guest.check("mediamount nvme0",f"{name} mounted read-only")
                guest.check("ls /mnt/media", "hello.txt")
                guest.check("cat /mnt/media/hello.txt", PROOF.decode().strip())
                guest.check("cd /mnt/media", ">")
                guest.check("mediaeject", "Media busy.")
                guest.check("cd /", ">")
                guest.check("mediaeject", "Media detached.")
                guest.check("mediamount nvme0",f"{name} mounted read-only")
                guest.check("mediaeject", "Media detached.")
        print("PASS: ext4 and exFAT VFS listing, byte-for-byte content, busy eject and NVMe remount.")
    assert [hashlib.sha256(p.read_bytes()).digest() for p in paths] == before


def usb_removable(image,directory):
    helpers = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
    rpc = runpy.run_path(str(ROOT / "scripts/test-qemu-platform.py"))["rpc"]
    kernel = ROOT / "build/handoff-test/kernel.elf"
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        port = reserved.getsockname()[1]
    # The scratch backend stays available when the USB device is removed.
    disk = image.resolve()
    scratch=directory / "usb-scratch.img"
    shutil.copyfile(disk,scratch)
    devices = ["-global", "virtio-mmio.force-legacy=false",
               "-drive", f"if=none,id=boot,file={disk},format=raw,readonly=on",
               "-device", "virtio-blk-device,drive=boot", "-device", "qemu-xhci,id=xhci,p3=0",
               "-blockdev", f"driver=file,filename={scratch},node-name=usb-file",
               "-blockdev", "driver=raw,file=usb-file,node-name=usb-disk",
               "-device", "usb-storage,bus=xhci.0,port=1,drive=usb-disk,id=spare",
               "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off"]
    with (helpers["session"](kernel, devices) as guest, socket.create_connection(("127.0.0.1",port),5) as client,
          client.makefile("rwb") as stream):
        assert b"QMP" in stream.readline()
        rpc(stream,"qmp_capabilities")
        helpers["timer"](guest)
        guest.check("storageinit", "/boot: FAT32 read-only")
        guest.check("removable mount usb", "Secondary FAT32 mounted")
        opened = guest.check("fopen /removable/CONFIG.TXT r", "Opened handle=")
        token = re.search(r"Opened handle=(\d+)",opened)[1]
        guest.check("removable eject", "Secondary volume busy")
        guest.check(f"fclose {token}", ">")
        rpc(stream,"device_del",{"id":"spare"})
        guest.check("removable lost", "Missing media detached.")
        guest.check("ls /boot", "HELLO.ELF")
        rpc(stream,"device_add",{"driver":"usb-storage","id":"spare","bus":"xhci.0","port":"1","drive":"usb-disk"})
        guest.check("removable mount usb rw", "Secondary FAT32 mounted")
        guest.check("ls /removable", "HELLO.ELF")
        guest.send("write /removable/REPLAY.TXT preserved-usb")
        guest.check("cat /removable/REPLAY.TXT","preserved-usb")
        guest.check("removable eject", "Secondary volume flushed and detached.")
        guest.check("removable mount usb","Secondary FAT32 mounted")
        guest.check("cat /removable/REPLAY.TXT","preserved-usb")
        guest.check("removable eject","Secondary volume flushed and detached.")
    print("PASS: USB busy eject, surprise removal, synchronized writable eject and durable remount, with primary volume intact.")


def gpt_boot(image, directory):
    helpers = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
    kernel = ROOT / "build/handoff-test/kernel.elf"
    disk = directory / "gpt-fat32.img"
    esp = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
    with image.open("rb") as source, disk.open("w+b") as target:
        mbr = source.read(512)
        first, count = struct.unpack_from("<II",mbr,454)
        assert first>=34 and count>65525
        blocks = first+count+64
        target.truncate(blocks*512)
        for at, data in gpt_regions(blocks,PART,(first,first+count-1),esp):
            target.seek(at)
            target.write(data)
        source.seek(first*512)
        target.seek(first*512)
        remaining=count*512
        while remaining:
            data=source.read(min(remaining,1024*1024))
            assert data
            target.write(data)
            remaining-=len(data)
    args = ["-global", "virtio-mmio.force-legacy=false",
            "-drive", f"if=none,id=boot,file={disk},format=raw,readonly=on",
            "-device", "virtio-blk-device,drive=boot"]
    with helpers["session"](kernel,args) as guest:
        helpers["timer"](guest)
        guest.check("storageinit 1d2c3b4a-1122-3344-8899-aabbccddeefe", "Boot partition ID unavailable")
        guest.check(f"storageinit {PART}", "/boot: FAT32 read-only")
        guest.check("ls /boot", "HELLO.ELF")
    print("PASS: live AArch64 FAT32 mount by GPT PARTUUID, with a missing ID refused.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-compiler", default="gcc")
    parser.add_argument("--qemu", action="store_true")
    parser.add_argument("--root-image", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT / "build", prefix="foreign-fs-") as temp:
        checks(Path(temp), args.host_compiler, args.qemu)
        if args.root_image:
            gpt_boot(args.root_image,Path(temp))
            usb_removable(args.root_image,Path(temp))
