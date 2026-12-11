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


def format_copy(source, destination, inodes, sentinel=None):
    if not source.is_file() or destination.suffix.lower() != ".img":
        raise ValueError("Use a regular input image and a new .img output")
    with source.open("rb") as original:
        original.seek(0,2)
        size = original.tell()
        if size % SECTOR:
            raise ValueError("Image must contain whole sectors")
        original.seek(0)
        first,sectors = data_partition(original.read(SECTOR),size//SECTOR)
        blocks = sectors//BLOCK_SECTORS
        bitmap = INODE_START+inodes
        bits_per_block = BLOCK_SECTORS*SECTOR*8
        data = bitmap+(blocks+bits_per_block-1)//bits_per_block
        if not 1 <= inodes <= 4096 or data >= blocks:
            raise ValueError("Inode table does not fit this partition")
        if sentinel is not None:
            name, payload = sentinel
            if inodes < 2 or data+2 > blocks or not 0 < len(payload) <= BLOCK_SECTORS*SECTOR:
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
            original.seek(end)
            disk.seek(end)
            shutil.copyfileobj(original,disk)
            disk.truncate(size)

            def put(relative_sector,payload):
                disk.seek((first+relative_sector)*SECTOR)
                disk.write(payload)

            put(0,struct.pack("<8s8Q",b"OUROSFV7",blocks,INODE_START,bitmap,data,inodes,
                              JOURNAL_START,JOURNAL_SECTORS,3))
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
            put(bitmap*BLOCK_SECTORS,((1 << used)-1).to_bytes((used+7)//8,"little"))
    return first,blocks


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path,help="Existing disk image. It remains unchanged.")
    parser.add_argument("destination",type=Path,help="New disk image with an empty v7 /data.")
    parser.add_argument("--inodes",type=int,default=32)
    args = parser.parse_args()
    try:
        start,blocks = format_copy(args.source,args.destination,args.inodes)
    except (OSError,ValueError) as error:
        parser.exit(1,f"mkfs-v7: {error}\n")
    home = INODE_START*BLOCK_SECTORS
    print(f"Created ownership-enabled v7 /data in {args.destination}")
    print(f"VolumeLba={start} JournalLba={start+JOURNAL_START} JournalSectors={JOURNAL_SECTORS} "
          f"HomeFirstLba={start+home} HomeSectors={blocks*BLOCK_SECTORS-home}")
