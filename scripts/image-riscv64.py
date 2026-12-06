"""Create the read-only FAT32 boot disk used by the RV64 QEMU target."""
from pathlib import Path
import hashlib
import shutil
import struct
import sys
from tempfile import TemporaryDirectory
import zipfile

SECTOR = 512
START = 2048
TOTAL = 67584
RESERVED = 32
FAT_SECTORS = 528
DATA = START + RESERVED + 2 * FAT_SECTORS
EOC = 0x0FFFFFFF


def write_disk(destination, data_partition, applications, label=b"OUROSRV64  "):
    if len(applications) > 15:
        raise ValueError("The RV64 boot directory has one cluster")
    mbr = bytearray(SECTOR)
    mbr[450] = 0x0C
    struct.pack_into("<II", mbr, 454, START, TOTAL)
    persistent = data_partition.read_bytes()
    if len(persistent) != 2048 * SECTOR or persistent[:8] != b"OUROSDAT":
        raise ValueError("expected the standard OurOS data partition")
    data_start = START + TOTAL
    mbr[466] = 0xDA
    struct.pack_into("<II", mbr, 470, data_start, len(persistent) // SECTOR)
    mbr[510:512] = b"\x55\xaa"
    boot = bytearray(SECTOR)
    boot[:11] = b"\xeb\x58\x90OUROS   "
    struct.pack_into("<HBHB", boot, 11, SECTOR, 1, RESERVED, 2)
    boot[21] = 0xF8
    struct.pack_into("<IIII", boot, 28, START, TOTAL, FAT_SECTORS, 0)
    struct.pack_into("<IHH", boot, 44, 2, 1, 6)
    boot[64] = 0x80
    boot[66] = 0x29
    if len(label) != 11:
        raise ValueError("expected an 11-byte FAT32 volume label")
    boot[71:90] = label + b"FAT32   "
    boot[510:512] = b"\x55\xaa"
    fat = bytearray(FAT_SECTORS * SECTOR)
    struct.pack_into("<III", fat, 0, 0x0FFFFFF8, EOC, EOC)
    directory = bytearray(SECTOR)
    directory[:11] = label
    directory[11] = 8
    nxt = 3
    names = set()
    with destination.open("wb") as disk:
        def write(lba, data):
            disk.seek(lba * SECTOR)
            disk.write(data)

        write(data_start, persistent)
        for slot, application in enumerate(applications, 1):
            stem, suffix = application.name.upper().split(".")
            name = f"{stem:8s}{suffix:3s}".encode("ascii")
            data = application.read_bytes()
            if len(name) != 11 or name in names or not data:
                raise ValueError(application)
            names.add(name)
            count = (len(data) + SECTOR - 1) // SECTOR
            if nxt + count - 2 > TOTAL - (DATA - START):
                raise ValueError("RV64 boot disk is full")
            offset = slot * 32
            directory[offset:offset + 11] = name
            directory[offset + 11] = 0x20
            struct.pack_into("<H", directory, offset + 20, nxt >> 16)
            struct.pack_into("<HI", directory, offset + 26, nxt & 0xFFFF, len(data))
            write(DATA + nxt - 2, data)
            for cluster in range(nxt, nxt + count):
                struct.pack_into("<I", fat, cluster * 4, EOC if cluster == nxt + count - 1 else cluster + 1)
            nxt += count
        info = bytearray(SECTOR)
        struct.pack_into("<II", info, 0, 0x41615252, 0)
        struct.pack_into("<III", info, 484, 0x61417272, TOTAL - (DATA - START) - (nxt - 2), nxt)
        struct.pack_into("<I", info, 508, 0xAA550000)
        write(0, mbr)
        for offset in (0, 6):
            write(START + offset, boot)
            write(START + offset + 1, info)
        for index in range(2):
            write(START + RESERVED + index * FAT_SECTORS, fat)
        write(DATA, directory)


def archive_image(destination, files):
    with TemporaryDirectory(dir=destination.parent) as stage:
        archive = Path(stage) / destination.name
        hashes = {}
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as output:
            for source in files:
                entry = zipfile.ZipInfo(source.name, date_time=(2026, 11, 8, 0, 0, 0))
                entry.compress_type = zipfile.ZIP_DEFLATED
                with source.open("rb") as stream:
                    hashes[source.name] = hashlib.file_digest(stream, "sha256").digest()
                with source.open("rb") as stream, output.open(entry, "w") as member:
                    shutil.copyfileobj(stream, member)
        with zipfile.ZipFile(archive) as output:
            if set(output.namelist()) != set(hashes):
                raise ValueError("Wrong files in the RV64 boot ZIP")
            for name, expected in hashes.items():
                with output.open(name) as member:
                    if hashlib.file_digest(member, "sha256").digest() != expected:
                        raise ValueError(f"Bad archived SHA-256 for {name}")
        archive.replace(destination)
    print(f"PASS: boot ZIP payloads verified at {destination}")


if __name__ == "__main__":
    if sys.argv[1] == "--archive":
        archive_image(Path(sys.argv[2]), list(map(Path, sys.argv[3:])))
    else:
        write_disk(Path(sys.argv[1]), Path(sys.argv[2]), list(map(Path, sys.argv[3:])))
