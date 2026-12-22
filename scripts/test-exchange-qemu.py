"""Exercise the opt-in FAT32 exchange partition on a disposable USB image."""

from hashlib import sha256
from pathlib import Path
import runpy
import shutil
import struct
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
memory = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
SECTOR = 512


def digest_region(disk, start, length):
    disk.seek(start)
    digest = sha256()
    while length:
        block = disk.read(min(length, 1024 * 1024))
        assert block
        digest.update(block)
        length -= len(block)
    return digest.digest()


def main(image, interchange=False):
    kernel = ROOT / "build/handoff-test/kernel.elf"
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        disk = Path(temporary) / "exchange.img"
        shutil.copyfile(image, disk)
        with disk.open("r+b") as output, image.open("rb") as source:
            mbr = bytearray(output.read(SECTOR))
            boot, sectors = struct.unpack_from("<II", mbr, 454)
            assert boot and sectors and not any(mbr[478:494])
            boot_hash = digest_region(source, boot * SECTOR, sectors * SECTOR)
            exchange = output.seek(0, 2) // SECTOR
            source.seek(boot * SECTOR)
            for offset in range(0, sectors, 2048):
                output.write(source.read(min(sectors - offset, 2048) * SECTOR))
            struct.pack_into("<B", mbr, 482, 0x0C)
            struct.pack_into("<II", mbr, 486, exchange, sectors)
            output.seek(0)
            output.write(mbr)
            output.seek(exchange * SECTOR)
            bpb = output.read(SECTOR)
            backup, = struct.unpack_from("<H", bpb, 50)
        devices = ["-device", "qemu-xhci,id=xhci,p3=0",
                   "-drive", f"file={disk},if=none,format=raw,id=fixture",
                   "-device", "usb-storage,bus=xhci.0,drive=fixture"]
        with memory["session"](kernel, devices) as guest:
            guest.check("storageinit", "/boot: FAT32 read-only")
            guest.check("exchange on", "unsupported filesystem format")
            guest.check("write /boot/forbidden.txt forbidden", "read-only filesystem")
        with disk.open("r+b") as output:
            for relative in (0, backup):
                output.seek((exchange + relative) * SECTOR + 71)
                output.write(b"OUROSEXCHNG")
        if interchange:
            from pyfatfs.PyFatFS import PyFatFS

            payload = bytes(range(251))*19
            with PyFatFS(str(disk), offset=exchange*SECTOR) as fs:
                fs.writebytes("/Host long payload.bin", payload)
                fs.writebytes("/Host empty file.txt", b"")
        with memory["session"](kernel, devices) as guest:
            guest.check("storageinit", "/boot: FAT32 read-only")
            memory["timer"](guest)
            guest.check("exchange on", "/exchange: FAT32 file writes enabled for this boot.")
            guest.check("appterm 20 /boot/FSCHK.ELF fat", "PASS: writable FAT32 LFN and descriptor truncation.")
            guest.wait("App resources restored")
            if interchange:
                guest.check("appshell", "OurOS EL0 shell")
                guest.check('cp "/exchange/Host long payload.bin" "/exchange/OurOS copied payload.bin" && echo copied',
                            "copied")
                guest.check('cp "/exchange/Host empty file.txt" "/exchange/OurOS copied empty.txt" && echo copied-empty',
                            "copied-empty")
                guest.check('sha256 "/exchange/OurOS copied payload.bin"', sha256(payload).hexdigest())
                guest.check("exit", "App resources restored")
            guest.check("poweroff", "Poweroff: storage synchronized and idle.")
        if interchange:
            with PyFatFS(str(disk), offset=exchange*SECTOR, read_only=True) as fs:
                if (fs.readbytes("/OurOS copied payload.bin") != payload or
                    fs.readbytes("/OurOS copied empty.txt") != b""):
                    raise RuntimeError("Independent FAT32 readback differs from the original fixtures")
        with memory["session"](kernel, devices) as guest:
            guest.check("storageinit", "/boot: FAT32 read-only")
            guest.check("exchange on", "/exchange: FAT32 file writes enabled for this boot.")
            memory["timer"](guest)
            guest.check("appshell", "OurOS EL0 shell")
            guest.check('cat "/exchange/OurOS FAT32 sample.txt"', "FAT write")
            if interchange:
                guest.check('sha256 "/exchange/OurOS copied payload.bin"', sha256(payload).hexdigest())
        with disk.open("rb") as output:
            assert digest_region(output, boot * SECTOR, sectors * SECTOR) == boot_hash
            reserved, = struct.unpack_from("<H", bpb, 14)
            fat_size, = struct.unpack_from("<I", bpb, 36)
            first = exchange + reserved
            assert digest_region(output, first * SECTOR, fat_size * SECTOR) == digest_region(
                output, (first + fat_size) * SECTOR, fat_size * SECTOR
            )
            if interchange:
                runpy.run_path(str(ROOT / "scripts/fsck-exchange.py"))["check"](output)
        cluster = (sectors - reserved - 2*fat_size)//bpb[13] + 1
        entry = (first+fat_size)*SECTOR + 4*cluster
        with disk.open("r+b") as output:
            output.seek(entry)
            assert output.read(4) == bytes(4)
            output.seek(entry)
            output.write(struct.pack("<I", 0x0fffffff))
        with memory["session"](kernel, devices) as guest:
            guest.check("storageinit", "/boot: FAT32 read-only")
            guest.check("exchange on", "corrupt filesystem")
            guest.check("exchange repair", "PASS: exchange FAT32 allocation and mirrors.")
            guest.check("exchange check", "PASS: exchange FAT32 allocation and mirrors.")
            guest.check("exchange on", "/exchange: FAT32 file writes enabled for this boot.")
            guest.check("poweroff", "Poweroff: storage synchronized and idle.")
        with disk.open("rb") as output:
            output.seek(entry)
            assert output.read(4) == bytes(4)
            assert digest_region(output, boot * SECTOR, sectors * SECTOR) == boot_hash
    print("PASS: exchange mount, FAT32 persistence, torn mirror write gate and repair; /boot bytes unchanged.")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), "--interchange" in sys.argv[2:])
