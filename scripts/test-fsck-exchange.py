"""Check independently constructed clean and corrupt exchange images."""

import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SECTOR, START, RESERVED, FAT_SECTORS = 512, 2048, 32, 513
CLUSTERS = 65525
DATA = START+RESERVED+2*FAT_SECTORS
SLOTS = RESERVED+2*FAT_SECTORS+CLUSTERS


def fixture(path, defect):
    with path.open("xb") as out:
        out.truncate((START+SLOTS)*SECTOR)

        def put(sector, data):
            out.seek(sector*SECTOR)
            out.write(data)

        mbr = bytearray(SECTOR)
        struct.pack_into("<B3xII", mbr, 482, 12, START, SLOTS)
        mbr[510:] = b"\x55\xaa"
        put(0, mbr)
        boot = bytearray(SECTOR)
        struct.pack_into("<HBHB", boot, 11, SECTOR, 1, RESERVED, 2)
        struct.pack_into("<II", boot, 32, SLOTS, FAT_SECTORS)
        struct.pack_into("<I", boot, 44, 2)
        boot[71:82] = b"OUROSEXCHNG"
        boot[510:] = b"\x55\xaa"
        put(START, boot)
        fat = bytearray(SECTOR)
        struct.pack_into("<5I", fat, 0, 0xFFFFFF8, 0xFFFFFFF, 0xFFFFFFF, 4, 0xFFFFFFF)
        if defect == "cycle":
            struct.pack_into("<I", fat, 16, 3)
        put(START+RESERVED, fat)
        if defect == "mirror":
            fat[16] ^= 1
        put(START+RESERVED+FAT_SECTORS, fat)
        directory = bytearray(SECTOR)
        struct.pack_into("<11sB14xHI", directory, 0, b"PAYLOAD BIN", 32, 3, 700)
        if defect == "cross-link":
            struct.pack_into("<11sB14xHI", directory, 32, b"SECOND  BIN", 32, 4, 4)
        elif defect == "long-name":
            directory[32:64] = b"\x41"+bytes(10)+b"\x0f"+bytes(20)
        elif defect == "directory":
            directory[11] |= 128
        put(DATA, directory)


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").digest()


if __name__ == "__main__":
    (ROOT / "build").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temp:
        for name, expected in (("clean", "PASS:"), ("mirror", "mirrors disagree"),
                               ("cycle", "cyclic or cross-linked"), ("cross-link", "cyclic or cross-linked"),
                               ("directory", "invalid FAT32 directory record"), ("long-name", "orphan FAT32")):
            path = Path(temp, name+".img")
            fixture(path, name)
            sha = digest(path)
            result = subprocess.run([sys.executable, ROOT / "scripts/fsck-exchange.py", path],
                                    capture_output=True, text=True)
            assert result.returncode == (0 if name == "clean" else 1) and expected in result.stdout+result.stderr, result
            assert digest(path) == sha, name
    print("PASS: independent FAT32 exchange fixtures detected mirror, cycle, cross-link and directory defects without changing any image.")
