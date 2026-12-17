"""Create the read-only FAT32 boot disk used by the RV64 QEMU target."""
from pathlib import Path
import hashlib
import shutil
import struct
import sys
from uuid import uuid4
import zipfile

SECTOR = 512
START = 2048
TOTAL = 67584
RESERVED = 32
FAT_SECTORS = 528
EOC = 0x0FFFFFFF


def write_disk(destination, data_partition, applications, label=b"OUROSRV64  ", efi_app=None, boot_sectors=TOTAL,
               library=None, libraries=()):
    libraries=([(library,b"LIBUOS  SO ")] if library else [])+[(path,None) for path in libraries]
    if len(libraries)>14:
        raise ValueError("Too many files in the boot library directory")
    first_application = 1 + bool(efi_app) + bool(libraries)
    root_clusters = max(1, (first_application + len(applications) + 15) // 16)
    mbr = bytearray(SECTOR)
    mbr[450] = 0xEF if efi_app else 0x0C
    fat_sectors = FAT_SECTORS if boot_sectors == TOTAL else (boot_sectors * 4 + SECTOR - 1) // SECTOR
    data_lba = START + RESERVED + 2 * fat_sectors
    struct.pack_into("<II", mbr, 454, START, boot_sectors)
    data_start = START + boot_sectors
    persistent = data_partition.read_bytes() if data_partition else None
    if persistent is not None:
        if len(persistent) != 2048 * SECTOR or persistent[:8] != b"OUROSDAT":
            raise ValueError("expected the standard OurOS data partition")
        mbr[466] = 0xDA
        struct.pack_into("<II", mbr, 470, data_start, len(persistent) // SECTOR)
    mbr[510:512] = b"\x55\xaa"
    boot = bytearray(SECTOR)
    boot[:11] = b"\xeb\x58\x90OUROS   "
    struct.pack_into("<HBHB", boot, 11, SECTOR, 1, RESERVED, 2)
    boot[21] = 0xF8
    struct.pack_into("<IIII", boot, 28, START, boot_sectors, fat_sectors, 0)
    struct.pack_into("<IHH", boot, 44, 2, 1, 6)
    boot[64] = 0x80
    boot[66] = 0x29
    if len(label) != 11:
        raise ValueError("expected an 11-byte FAT32 volume label")
    boot[71:90] = label + b"FAT32   "
    boot[510:512] = b"\x55\xaa"
    fat = bytearray(fat_sectors * SECTOR)
    struct.pack_into("<II", fat, 0, 0x0FFFFFF8, EOC)
    for cluster in range(2, 2 + root_clusters):
        struct.pack_into("<I", fat, cluster * 4, EOC if cluster == 1 + root_clusters else cluster + 1)
    directory = bytearray(root_clusters * SECTOR)
    directory[:11] = label
    directory[11] = 8
    nxt = 2 + root_clusters
    names = set()
    with destination.open("wb") as disk:
        def write(lba, data):
            disk.seek(lba * SECTOR)
            disk.write(data)

        def directory_entry(directory, offset, name, cluster, attributes, size=0):
            directory[offset:offset + 11] = name
            directory[offset + 11] = attributes
            struct.pack_into("<H", directory, offset + 20, cluster >> 16)
            struct.pack_into("<HI", directory, offset + 26, cluster & 0xFFFF, size)

        def regular(directory, slot, application, name):
            nonlocal nxt
            data = application.read_bytes()
            if len(name) != 11 or not data:
                raise ValueError(application)
            count = (len(data) + SECTOR - 1) // SECTOR
            if nxt + count - 2 > boot_sectors - (data_lba - START):
                raise ValueError("Boot disk is full")
            directory_entry(directory, slot*32, name, nxt, 0x20, len(data))
            write(data_lba + nxt - 2, data)
            for cluster in range(nxt, nxt + count):
                struct.pack_into("<I", fat, cluster * 4, EOC if cluster == nxt + count - 1 else cluster + 1)
            nxt += count

        if persistent is not None:
            write(data_start, persistent)
        else:
            disk.truncate(data_start * SECTOR)
        if efi_app:
            efi_cluster, boot_cluster = nxt, nxt + 1
            nxt += 2
            directory_entry(directory, 32, b"EFI        ", efi_cluster, 0x10)
            efi_dir, boot_dir = bytearray(SECTOR), bytearray(SECTOR)
            for parent, cluster, parent_cluster in ((efi_dir, efi_cluster, 0), (boot_dir, boot_cluster, efi_cluster)):
                directory_entry(parent, 0, b".          ", cluster, 0x10)
                directory_entry(parent, 32, b"..         ", parent_cluster, 0x10)
                struct.pack_into("<I", fat, cluster*4, EOC)
            directory_entry(efi_dir, 64, b"BOOT       ", boot_cluster, 0x10)
            regular(boot_dir, 2, efi_app, b"BOOTX64 EFI")
            write(data_lba + efi_cluster - 2, efi_dir)
            write(data_lba + boot_cluster - 2, boot_dir)
        if libraries:
            cluster = nxt
            nxt += 1
            directory_entry(directory, (first_application - 1)*32, b"LIB        ", cluster, 0x10)
            lib_dir = bytearray(SECTOR)
            directory_entry(lib_dir, 0, b".          ", cluster, 0x10)
            directory_entry(lib_dir, 32, b"..         ", 0, 0x10)
            struct.pack_into("<I", fat, cluster*4, EOC)
            linked_names=set()
            for slot,(path,alias) in enumerate(libraries,2):
                stem,suffix=path.name.upper().split(".")
                name=alias or f"{stem:8s}{suffix:3s}".encode("ascii")
                if name in linked_names or len(name)!=11:
                    raise ValueError(path)
                linked_names.add(name)
                regular(lib_dir,slot,path,name)
            write(data_lba + cluster - 2, lib_dir)
        for slot, application in enumerate(applications, first_application):
            stem, suffix = application.name.upper().split(".")
            name = f"{stem:8s}{suffix:3s}".encode("ascii")
            if name in names:
                raise ValueError(application)
            names.add(name)
            regular(directory, slot, application, name)
        info = bytearray(SECTOR)
        struct.pack_into("<II", info, 0, 0x41615252, 0)
        struct.pack_into("<III", info, 484, 0x61417272, boot_sectors - (data_lba - START) - (nxt - 2), nxt)
        struct.pack_into("<I", info, 508, 0xAA550000)
        write(0, mbr)
        for offset in (0, 6):
            write(START + offset, boot)
            write(START + offset + 1, info)
        for index in range(2):
            write(START + RESERVED + index * fat_sectors, fat)
        write(data_lba, directory)


def archive_image(destination, files, *, size_limit=None):
    # Create the staged ZIP in the destination directory so it inherits that
    # directory's permissions when the verified file is published on Windows.
    archive = destination.with_name(f".{destination.name}.{uuid4().hex}.part")
    stream = archive.open("xb")
    try:
        hashes = {}
        with stream, zipfile.ZipFile(stream, "w", compression=zipfile.ZIP_DEFLATED) as output:
            for source in files:
                entry = zipfile.ZipInfo(source.name, date_time=(2026, 11, 8, 0, 0, 0))
                entry.compress_type = zipfile.ZIP_DEFLATED
                with source.open("rb") as original:
                    hashes[source.name] = hashlib.file_digest(original, "sha256").hexdigest()
                with source.open("rb") as original, output.open(entry, "w") as member:
                    shutil.copyfileobj(original, member)
        with zipfile.ZipFile(archive) as output:
            if set(output.namelist()) != set(hashes):
                raise ValueError("Wrong files in the RV64 boot ZIP")
            for name, expected in hashes.items():
                with output.open(name) as member:
                    if hashlib.file_digest(member, "sha256").hexdigest() != expected:
                        raise ValueError(f"Bad archived SHA-256 for {name}")
        if size_limit is not None and archive.stat().st_size >= size_limit:
            raise ValueError("ZIP exceeds the publishing size limit")
        archive.replace(destination)
    finally:
        archive.unlink(missing_ok=True)
    print(f"PASS: boot ZIP payloads verified at {destination}")
    return hashes


if __name__ == "__main__":
    if sys.argv[1] == "--archive":
        archive_image(Path(sys.argv[2]), list(map(Path, sys.argv[3:])))
    else:
        import argparse

        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("destination", type=Path)
        parser.add_argument("data", type=Path)
        parser.add_argument("applications", type=Path, nargs="+")
        parser.add_argument("--library", type=Path)
        args = parser.parse_args()
        write_disk(args.destination, args.data, args.applications, library=args.library)
