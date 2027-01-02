"""Copy an OurOS disk image with a fresh ownership-enabled v7 /data partition."""
import argparse
import hashlib
import shutil
import struct
from pathlib import Path

SECTOR = 512
BLOCK_SECTORS = 8
INODE_START = 10
JOURNAL_START = 8
JOURNAL_SECTORS = 57
DATA_MIB = 1024
# An 8 GiB wide file needs about 14% more for its extent tree blocks.
WIDE_DATA_MIB = 16384


def data_partition(mbr, disk_sectors):
    if len(mbr) != SECTOR or mbr[510:] != b"\x55\xaa":
        raise ValueError("Expected a valid MBR")
    partitions = []
    for offset in range(446, 510, 16):
        kind = mbr[offset+4]
        start, sectors = struct.unpack_from("<II", mbr, offset+8)
        if not kind and not start and not sectors:
            continue
        if not kind or not sectors or start < 2048 or start+sectors > min(disk_sectors, 0xffffffff):
            raise ValueError("Invalid MBR partition bounds")
        if any(start < other+length and other < start+sectors for _,other,length in partitions):
            raise ValueError("Overlapping MBR partitions")
        partitions.append((kind,start,sectors))
    data = [(start,sectors) for kind,start,sectors in partitions if kind == 0xDA]
    if len(data) != 1 or data[0][1] < 2048:
        raise ValueError("Expected one OurOS /data partition of at least 1 MiB")
    return data[0]


def format_copy(source, destination, inodes, sentinel=None, *, data_mib=None, path_cow=False, large_index=False,
                compressed=False, wide_files=False):
    if not source.is_file() or destination.suffix.lower() != ".img":
        raise ValueError("Use a regular input image and a new .img output")
    with source.open("rb") as original:
        original.seek(0,2)
        size = original.tell()
        if size % SECTOR:
            raise ValueError("Image must contain whole sectors")
        original.seek(0)
        mbr = bytearray(original.read(SECTOR))
        first,sectors = data_partition(mbr,size//SECTOR)
        old_end = (first+sectors)*SECTOR
        if data_mib is not None:
            limit = WIDE_DATA_MIB if wide_files else DATA_MIB
            if not 1 <= data_mib <= limit or old_end != size:
                raise ValueError(f"Resizing requires a final /data partition and 1 to {limit} MiB")
            sectors = data_mib*1024*1024//SECTOR
            entry = next(i for i in range(446, 510, 16) if mbr[i+4] == 0xDA)
            struct.pack_into("<I",mbr,entry+12,sectors)
            size = (first+sectors)*SECTOR
            data_partition(mbr,size//SECTOR)
        blocks = sectors//BLOCK_SECTORS
        bitmap = INODE_START+inodes
        bits_per_block = BLOCK_SECTORS*SECTOR*8
        data = bitmap+(blocks+bits_per_block-1)//bits_per_block
        if not 1 <= inodes <= 4096 or data >= blocks:
            raise ValueError("Inode table does not fit this partition")
        if sentinel is not None:
            name, payload = sentinel
            if inodes < 2 or data+2+int(large_index) > blocks or not 0 < len(payload) <= BLOCK_SECTORS*SECTOR:
                raise ValueError("Sentinel does not fit the volume")
            if not name or len(name) >= 64 or b"/" in name or b"\0" in name:
                raise ValueError("Invalid sentinel name")
        with destination.open("xb") as disk:
            # Copy all bytes outside /data. The newly created gap reads as zero.
            original.seek(0)
            remaining = first*SECTOR
            while remaining:
                chunk = original.read(min(remaining,1024*1024))
                if not chunk:
                    raise ValueError("Source image was truncated")
                disk.write(chunk)
                remaining -= len(chunk)
            end = (first+sectors)*SECTOR
            original.seek(old_end)
            disk.seek(end)
            shutil.copyfileobj(original,disk)
            disk.truncate(size)
            disk.seek(0)
            disk.write(mbr)

            def put(relative_sector,payload):
                disk.seek((first+relative_sector)*SECTOR)
                disk.write(payload)

            features = 3 | (4 if path_cow or compressed or wide_files else 0) | (8 if large_index else 0)
            features |= (16 if compressed else 0) | (32 if wide_files else 0)
            put(0,struct.pack("<8s8Q",b"OUROSFV7",blocks,INODE_START,bitmap,data,inodes,
                              JOURNAL_START,JOURNAL_SECTORS,features))
            put(INODE_START*BLOCK_SECTORS,struct.pack("<QQ",2,1))
            used = data
            if sentinel is not None:
                inode = bytearray(SECTOR)
                struct.pack_into("<4Q", inode, 0, 1, 1, len(payload), data)
                inode[32:32+len(name)] = name
                struct.pack_into("<Q", inode, 96, 0o1444)
                put((INODE_START+1)*BLOCK_SECTORS, inode)
                block = payload.ljust(BLOCK_SECTORS*SECTOR, b"\0")
                put(data*BLOCK_SECTORS, struct.pack("<5Q", 0, 1, 0, data+1, 1)+hashlib.sha256(block).digest())
                put((data+1)*BLOCK_SECTORS, block)
                used += 2
                if large_index:
                    name_hash = ((2166136261 ^ 1)*16777619)&0xffffffff
                    for char in name:
                        name_hash = ((name_hash ^ char)*16777619)&0xffffffff
                    bucket = (name_hash ^ (name_hash >> 16))&2047
                    root = bytearray(SECTOR)
                    struct.pack_into("<QQ", root, 0, 2, 1)
                    struct.pack_into("<Q", root, 72, used)
                    put(INODE_START*BLOCK_SECTORS, root)
                    table = bytearray(BLOCK_SECTORS*SECTOR)
                    struct.pack_into("<H", table, bucket*2, 2)
                    put(used*BLOCK_SECTORS, table)
                    used += 1
            put(bitmap*BLOCK_SECTORS,((1 << used)-1).to_bytes((used+7)//8,"little"))
    return first,blocks


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path,help="Existing disk image. It remains unchanged.")
    parser.add_argument("destination",type=Path,help="New disk image with an empty v7 /data.")
    parser.add_argument("--inodes",type=int,default=32)
    parser.add_argument("--data-mib",type=int,
                        help=f"Set the size of the last /data partition in MiB, up to {DATA_MIB} "
                             f"or {WIDE_DATA_MIB} with --wide-files")
    parser.add_argument("--path-cow",action="store_true",help="Enable shared subtree updates for reflinked files")
    parser.add_argument("--large-index",action="store_true",help="Enable the extended inode and directory indexes")
    parser.add_argument("--compressed",action="store_true",help="Opt into transparent compressed data blocks (requires the updated reader)")
    parser.add_argument("--wide-files", action="store_true", help="Enable sparse files up to 8 GiB on a new volume")
    args = parser.parse_args()
    try:
        start,blocks = format_copy(args.source,args.destination,args.inodes,
                                    data_mib=args.data_mib,path_cow=args.path_cow,large_index=args.large_index,
                                    compressed=args.compressed,wide_files=args.wide_files)
    except (OSError,ValueError) as error:
        parser.exit(1,f"mkfs-v7: {error}\n")
    home = INODE_START*BLOCK_SECTORS
    print(f"Created ownership-enabled v7 /data in {args.destination}")
    print(f"VolumeLba={start} JournalLba={start+JOURNAL_START} JournalSectors={JOURNAL_SECTORS} "
          f"HomeFirstLba={start+home} HomeSectors={blocks*BLOCK_SECTORS-home}")
