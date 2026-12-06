"""Create and verify a Pi 5 dual-slot image from a verified two-partition image."""
import argparse
import hashlib
import shutil
import struct
import tempfile
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

SECTOR = 512
END = 0x0FFFFFFF
AUTOBOOT = b"[all]\ntryboot_a_b=1\nboot_partition=1\n[tryboot]\nboot_partition=4\n"


def read(file, lba, sectors=1):
    file.seek(lba * SECTOR)
    data = file.read(sectors * SECTOR)
    if len(data) != sectors * SECTOR:
        raise ValueError("truncated disk image")
    return bytearray(data)


def write(file, lba, data):
    file.seek(lba * SECTOR)
    file.write(data)


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


class Fat:
    def __init__(self, file, start, length):
        self.file, self.start = file, start
        self.bpb = read(file, start)
        self.reserved = struct.unpack_from("<H", self.bpb, 14)[0]
        self.fatsize = u32(self.bpb, 36)
        if (self.bpb[11:14] != b"\x00\x02\x01" or self.bpb[16] != 2 or
                self.reserved < 9 or not self.fatsize or u32(self.bpb, 44) != 2 or
                length != u32(self.bpb, 32) or self.bpb[-2:] != b"\x55\xaa"):
            raise ValueError("unsupported boot volume geometry")
        self.first = start + self.reserved + self.fatsize * 2
        self.limit = start + length - self.first + 2
        if not 65527 <= self.limit <= self.fatsize * SECTOR // 4:
            raise ValueError("invalid FAT32 cluster count")

    def cluster(self, number):
        if not 2 <= number < self.limit:
            raise ValueError("invalid FAT cluster")
        return self.first + number - 2

    def table(self, number, value=None):
        sector, offset = divmod(number * 4, SECTOR)
        primary = self.start + self.reserved + sector
        data = read(self.file, primary)
        if value is None:
            return u32(data, offset) & END
        struct.pack_into("<I", data, offset, value)
        for lba in (primary, primary + self.fatsize):
            write(self.file, lba, data)

    def chain(self, number):
        seen = set()
        while number < 0x0FFFFFF8:
            if number in seen:
                raise ValueError("FAT chain loop")
            seen.add(number)
            yield self.cluster(number)
            number = self.table(number)

    def identify(self, label):
        struct.pack_into("<I", self.bpb, 28, self.start)
        self.bpb[71:82] = label
        write(self.file, self.start, self.bpb)
        write(self.file, self.start + 6, self.bpb)
        root = read(self.file, self.first)
        if root[11] not in (0, 8):
            raise ValueError("unexpected root volume-label position")
        root[:12] = label + b"\x08"
        write(self.file, self.first, root)

    def find(self, name):
        for lba in self.chain(2):
            data = read(self.file, lba)
            for offset in range(0, SECTOR, 32):
                row = data[offset:offset+32]
                if not row[0]:
                    return None
                if row[:11] == name and row[11] == 32:
                    return ((struct.unpack_from("<H", row, 20)[0] << 16) |
                            struct.unpack_from("<H", row, 26)[0], u32(row, 28))
        return None

    def contents(self, name):
        info = self.find(name)
        if info is None:
            raise ValueError(f"missing {name!r}")
        cluster, size = info
        data = b"".join(read(self.file, lba) for lba in self.chain(cluster))
        if not (size <= len(data) < size + SECTOR):
            raise ValueError(f"bad FAT chain size for {name!r}")
        return data[:size]

    def recovery(self):
        info = self.find(b"CMDLINE TXT")
        if info is None or info[1] > SECTOR:
            raise ValueError("expected a one-sector CMDLINE.TXT")
        cluster, size = info
        data = self.contents(b"CMDLINE TXT")
        original = b"ouros.startup=shell"
        recovery = b"ouros.startup=resc "
        if data.split().count(original) != 1 or len(original) != len(recovery):
            raise ValueError("expected exactly one shell startup argument")
        tokens = data.split()
        if any(t.startswith(b"ouros.startup=") and t != original for t in tokens):
            raise ValueError("duplicate startup argument")
        write(self.file,self.cluster(cluster),data.replace(original,recovery).ljust(SECTOR,b"\0"))

    def autoboot(self):
        if self.find(b"AUTOBOOTTXT"):
            raise ValueError("source already contains autoboot.txt")
        info = read(self.file, self.start + 1)
        free, cluster = u32(info, 488), u32(info, 492)
        if not 2 <= cluster < self.limit or not 1 <= free < self.limit or self.table(cluster):
            raise ValueError("invalid free cluster hint")
        for lba in self.chain(2):
            block = read(self.file, lba)
            for pos in range(0, SECTOR, 32):
                if not block[pos]:
                    struct.pack_into("<11sB8xH4xHI", block, pos, b"AUTOBOOTTXT", 32,
                                     cluster >> 16, cluster & 0xffff, len(AUTOBOOT))
                    self.table(cluster, END)
                    write(self.file, self.cluster(cluster), AUTOBOOT.ljust(SECTOR,b"\0"))
                    write(self.file, lba, block)
                    struct.pack_into("<II", info, 488, free-1, cluster+1)
                    for offset in (1, 7):
                        write(self.file, self.start+offset, info)
                    return
        raise ValueError("no free root directory entry")


def partition(table, slot):
    entry = 446 + slot * 16
    return table[entry+4], u32(table, entry+8), u32(table, entry+12)


def add_partition(mbr, slot, start, length):
    struct.pack_into("<8sII", mbr, 446+slot*16,
                     b"\x00\xfe\xff\xff\x0c\xfe\xff\xff", start, length)


def generate(source, target):
    with source.open("rb") as src, target.open("w+b") as out:
        mbr = read(src, 0)
        kind, a_start, length = partition(mbr, 0)
        data_kind, data_start, data_length = partition(mbr, 1)
        if (mbr[-2:] != b"\x55\xaa" or kind not in (11, 12) or data_kind != 0xda or
                not a_start or not data_length or a_start + length > data_start or
                len(read(src, data_start+data_length-1)) != SECTOR or
                any(mbr[478:510])):
            raise ValueError("expected a two-partition OurOS image")
        exchange = (max(data_start+data_length, source.stat().st_size//SECTOR)+2047)//2048*2048
        b_start = exchange + length
        src.seek(0)
        shutil.copyfileobj(src, out, 1024*1024)
        out.truncate((b_start+length)*SECTOR)
        # Copy the unmodified boot slot before adding A's firmware selector.
        for offset in range(0,length,2048):
            write(out,b_start+offset,read(src,a_start+offset,min(2048,length-offset)))
        a = Fat(out,a_start,length)
        b = Fat(out,b_start,length)
        a.identify(b"OUROSA     ")
        b.identify(b"OUROSB     ")
        b.recovery()
        a.autoboot()
        for offset in (0,1,2,6,7,8):
            write(out,exchange+offset,read(out,a_start+offset))
        shared = Fat(out,exchange,length)
        shared.identify(b"OUROSEXCHNG")
        for cluster, value in enumerate((0x0FFFFFF8,END,END)):
            shared.table(cluster,value)
        info = read(out,exchange+1)
        struct.pack_into("<II", info, 488, shared.limit-3, 3)
        for offset in (1,7):
            write(out,exchange+offset,info)
        add_partition(mbr,2,exchange,length)
        add_partition(mbr,3,b_start,length)
        write(out,0,mbr)
        if (a.contents(b"AUTOBOOTTXT") != AUTOBOOT or b.find(b"AUTOBOOTTXT") is not None or
                a.contents(b"OUROS   IMG") != b.contents(b"OUROS   IMG") or
                a.contents(b"CONFIG  TXT") != b.contents(b"CONFIG  TXT") or
                b"ouros.startup=resc" not in b.contents(b"CMDLINE TXT").split() or
                shared.find(b"OUROS   IMG") is not None or
                read(out,data_start,data_length) != read(src,data_start,data_length)):
            raise ValueError("image contents failed verification")
        for vol,label in ((a,b"OUROSA     "),(b,b"OUROSB     "),(shared,b"OUROSEXCHNG")):
            if any(read(out,vol.start+i)[71:82] != label for i in (0,6)):
                raise ValueError("volume label mismatch")
        print("PASS: both FAT boot slots, tryboot selector, empty exchange and preserved /data")


def digest(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def package(source, destination):
    destination.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        image = Path(tmp) / (destination.stem + ".img")
        archive = Path(tmp) / destination.name
        generate(source,image)
        with image.open("rb") as data:
            expected=digest(data)
        with ZipFile(archive,"w",ZIP_DEFLATED) as zip_file:
            entry=ZipInfo(image.name,date_time=(2026,11,8,0,0,0))
            entry.compress_type=ZIP_DEFLATED
            with image.open("rb") as data, zip_file.open(entry,"w") as member:
                shutil.copyfileobj(data,member,1024*1024)
        with ZipFile(archive) as zip_file, zip_file.open(image.name) as data:
            if digest(data) != expected:
                raise ValueError("ZIP round-trip hash mismatch")
        if archive.stat().st_size >= 100000000:
            raise ValueError("ZIP exceeds the publishing size limit")
        archive.replace(destination)
        print(f"ZIP: {destination}\nSHA256 (uncompressed image): {expected}")


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path)
    parser.add_argument("archive",type=Path)
    args=parser.parse_args()
    if args.archive.suffix.lower() != ".zip" or not args.source.is_file() or args.source.resolve()==args.archive.resolve():
        parser.error("provide a regular input image and a separate .zip output path")
    package(args.source,args.archive)
