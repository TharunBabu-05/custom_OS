"""Check the third MBR partition of a regular OurOS image with optional offline repair."""

import argparse
from array import array
import os
from pathlib import Path
import stat
import struct
import sys


SECTOR = 512
MASK = 0x0FFFFFFF
END = 0x0FFFFFF8
BAD = 0x0FFFFFF7


def number(data, offset, width):
    return int.from_bytes(data[offset:offset+width], "little")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_at(source, sector, count=1):
    source.seek(sector*SECTOR)
    data = source.read(count*SECTOR)
    require(len(data) == count*SECTOR, "short image read")
    return data


def geometry(source):
    info = os.fstat(source.fileno())
    require(stat.S_ISREG(info.st_mode) and info.st_size % SECTOR == 0, "expected a regular sector-aligned image")
    mbr = read_at(source, 0)
    require(mbr[-2:] == b"\x55\xaa", "invalid MBR signature")
    partitions = []
    for slot in range(4):
        kind, start, count = struct.unpack_from("<B3xII", mbr, 450+slot*16)
        if not (kind or start or count):
            continue
        require(kind and start and count and start+count <= info.st_size//SECTOR, "invalid MBR partition bounds")
        require(all(start+count <= low or high <= start for low, high in partitions), "overlapping MBR partitions")
        partitions.append((start, start+count))
    kind, start, count = struct.unpack_from("<B3xII", mbr, 482)
    require(kind in (11, 12) and start and count, "missing FAT32 exchange partition in MBR slot three")
    boot = read_at(source, start)
    spc, reserved, mirrors = struct.unpack_from("<BHB", boot, 13)
    sectors, fat = struct.unpack_from("<II", boot, 32)
    root = number(boot, 44, 4)
    overhead = reserved+2*fat
    require(boot[-2:] == b"\x55\xaa" and boot[71:82] == b"OUROSEXCHNG" and
            number(boot, 11, 2) == SECTOR and 0 < spc <= 128 and spc & (spc-1) == 0 and
            mirrors == 2 and reserved and fat and overhead < sectors <= count and
            not any(boot[17:21]) and not any(boot[22:24]) and not number(boot, 42, 2) and
            not number(boot, 40, 2) & 0x80, "invalid FAT32 exchange geometry")
    clusters = (sectors-overhead)//spc
    require(65525 <= clusters <= 0x0FFFFFED and 2 <= root < clusters+2 and
            (clusters+2)*4 <= fat*SECTOR, "invalid FAT32 cluster count or root")
    require(fat <= ((clusters+2)*4+SECTOR-1)//SECTOR+128, "oversized FAT padding")
    return start+reserved, fat, start+overhead, spc, clusters+2, root


def lfn_name(rows, alias):
    if not rows:
        return None
    require(len(rows) <= 20, "overlong FAT32 long name")
    checksum = 0
    for byte in alias:
        checksum = (((checksum & 1) << 7)+(checksum >> 1)+byte)&255
    units = bytearray()
    for index, row in enumerate(reversed(rows), 1):
        require(row[0] == index+(0x40 if index == len(rows) else 0) and row[12] == 0 and
                row[13] == checksum and row[26:28] == b"\0\0", "invalid FAT32 long-name record")
        units += row[1:11]+row[14:26]+row[28:32]
    pairs = [units[i:i+2] for i in range(0, len(units), 2)]
    if b"\0\0" in pairs:
        end = pairs.index(b"\0\0")
        require(all(pair == b"\xff\xff" for pair in pairs[end+1:]), "invalid FAT32 long-name padding")
        pairs = pairs[:end]
    require(0 < len(pairs) <= 255 and b"\xff\xff" not in pairs, "invalid FAT32 long-name length")
    name = b"".join(pairs).decode("utf-16le")
    require(name not in (".", "..") and not any(ord(c)<32 or c in '\\/:*?"<>|' for c in name), "invalid FAT32 long name")
    return name


def load_fat(source, first, sectors, limit):
    fat = array("I")
    for at in range(0, sectors, 128):
        count = min(128, sectors-at)
        table = read_at(source, first+at, count)
        if len(fat) < limit:
            fat.frombytes(table[:4*(limit-len(fat))])
    if sys.byteorder != "little":
        fat.byteswap()
    return fat


def walk(source, layout, fat):
    _, _, data, spc, limit, root = layout
    require(len(fat) == limit and fat[0]&MASK >= END and fat[1]&0x03FFFFFF == 0x03FFFFFF, "invalid reserved FAT entries")
    claimed = bytearray(limit)

    def chain(start):
        cluster = start
        while True:
            require(2 <= cluster < limit, "chain points outside the data region")
            require(not claimed[cluster], "cyclic or cross-linked FAT chain")
            claimed[cluster] = 1
            yield cluster
            cluster = fat[cluster]&MASK
            if cluster >= END:
                return

    directories = [(root, 0)]
    file_count = directory_count = 0
    while directories:
        start, parent = directories.pop()
        directory_count += 1
        names, dots, pending = set(), set(), []
        ended = False
        for cluster in chain(start):
            if ended:
                continue
            block = read_at(source, data+(cluster-2)*spc, spc)
            for pos in range(0, len(block), 32):
                row = block[pos:pos+32]
                lead, attr = row[0], row[11]
                if lead in (0, 0xE5):
                    require(not pending, "orphan FAT32 long-name record")
                    if not lead:
                        ended = True
                        break
                    continue
                if attr == 15:
                    pending.append(row)
                    require(len(pending) <= 20, "overlong FAT32 long-name chain")
                    continue
                alias = row[:11]
                long_name = lfn_name(pending, alias)
                pending.clear()
                target = number(row, 20, 2)*65536+number(row, 26, 2)
                length = number(row, 28, 4)
                require(not attr&0xC0 and target <= MASK and (not attr&0x18 or length == 0), "invalid FAT32 directory record")
                if attr&8:
                    require(parent == 0 and not (attr&16 or long_name or target), "invalid FAT32 volume label")
                    continue
                if alias in (b".          ", b"..         "):
                    wanted = start if alias[1] == 32 else parent
                    require(parent and attr&16 and alias not in dots and not long_name and
                            (target == wanted or (wanted == root and target == 0)), "invalid FAT32 dot entry")
                    dots.add(alias)
                    continue
                parts = [part.rstrip(b" ") for part in (alias[:8], alias[8:])]
                require(parts[0] and all(all(c>=33 and c not in b'"*+,./:;<=>?[\\]|' for c in part)
                                          for part in parts), "invalid FAT32 short name")
                short_name = b".".join(part for part in parts if part).decode("cp437")
                keys = {short_name.casefold()} | ({long_name.casefold()} if long_name else set())
                require(not names.intersection(keys), "duplicate FAT32 directory name")
                names.update(keys)
                if attr&16:
                    require(target >= 2, "directory has no FAT32 cluster")
                    directories.append((target, start))
                else:
                    file_count += 1
                    expected = (length+spc*SECTOR-1)//(spc*SECTOR)
                    actual = sum(1 for _ in chain(target)) if target else 0
                    require(actual == expected, "file length disagrees with FAT chain")
        require(not pending and (not parent or len(dots)==2), "incomplete FAT32 directory")
    return (file_count, directory_count, claimed.count(1)), claimed


def check(source):
    layout = geometry(source)
    primary, sectors, _, _, limit, _ = layout
    for at in range(0, sectors, 128):
        count = min(128, sectors-at)
        require(read_at(source, primary+at, count) ==
                read_at(source, primary+sectors+at, count), "FAT mirrors disagree")
    fat = load_fat(source, primary, sectors, limit)
    stats, claimed = walk(source, layout, fat)
    for cluster in range(2, limit):
        if fat[cluster]&MASK not in (0, BAD):
            require(claimed[cluster], "unreachable allocated FAT32 cluster")
    return stats


def repair(source):
    layout = geometry(source)
    primary, sectors, _, _, limit, _ = layout
    candidates = []
    for base in (primary, primary+sectors):
        fat = load_fat(source, base, sectors, limit)
        try:
            _, claimed = walk(source, layout, fat)
        except (ValueError, UnicodeError):
            continue
        for i in range(2, limit):
            if not claimed[i] and fat[i]&MASK != BAD:
                fat[i] &= ~MASK
        candidates.append((base, fat))
    require(candidates, "neither FAT mirror describes a consistent directory tree")
    base, fat = candidates[0]
    if len(candidates) == 2:
        peer = candidates[1][1]
        # Preserve every bad-cluster marker, even if just one readable copy has it.
        for i in range(2, limit):
            left, right = fat[i]&MASK, peer[i]&MASK
            if {left, right} == {0, BAD}:
                fat[i] = (fat[i]&~MASK) | BAD
            else:
                require(left == right or min(left, right) >= END,
                        "ambiguous FAT mirrors describe different live or bad chains")
    else:
        peer = load_fat(source, primary+sectors if base == primary else primary, sectors, limit)
        for i in range(2, limit):
            if peer[i]&MASK == BAD:
                require(fat[i]&MASK in (0, BAD), "bad-cluster marker conflicts with live data")
                fat[i] = (fat[i]&~MASK) | BAD

    if sys.byteorder != "little":
        fat.byteswap()
    table = fat.tobytes()
    if sys.byteorder != "little":
        fat.byteswap()
    # Retain padding from the verified copy. Update the other FAT first so
    # the selected live mapping remains available if the repair is interrupted.
    padding = len(table)%SECTOR
    if padding:
        table += read_at(source, base+len(table)//SECTOR)[padding:]
    for at in range(len(table)//SECTOR, sectors):
        table += read_at(source, base+at)
    for mirror in (primary+sectors if base == primary else primary, base):
        source.seek(mirror*SECTOR)
        source.write(table)
        source.flush()
        os.fsync(source.fileno())

    mbr = read_at(source, 0)
    start = number(mbr, 486, 4)
    boot = read_at(source, start)
    fsinfo, backup = number(boot, 48, 2), number(boot, 50, 2)
    free = sum(not value&MASK for value in fat[2:])
    hint = next((i for i in range(2, limit) if not fat[i]&MASK), 0xffffffff)
    if 0 < fsinfo < primary-start:
        for offset in dict.fromkeys((fsinfo, backup+fsinfo)):
            if offset >= primary-start:
                continue
            row = bytearray(read_at(source, start+offset))
            if row[:4] == b"RRaA" and row[484:488] == b"rrAa" and row[508:] == b"\0\0\x55\xaa":
                struct.pack_into("<II", row, 488, free, hint)
                source.seek((start+offset)*SECTOR)
                source.write(row)
        source.flush()
        os.fsync(source.fileno())
    return check(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--repair", action="store_true", help="repair an unmounted image in place")
    args = parser.parse_args()
    try:
        require(args.image.is_file(), "expected a regular image file")
        with args.image.open("r+b" if args.repair else "rb") as source:
            files, directories, clusters = (repair if args.repair else check)(source)
    except (ValueError, OSError) as error:
        parser.exit(1, f"fsck-exchange: {error}\n")
    print(f"PASS: exchange FAT32 mirrors, {files} files, {directories} directories and {clusters} reachable clusters.")


if __name__ == "__main__":
    main()
