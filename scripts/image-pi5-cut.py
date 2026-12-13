"""Create a marked spare-media image for the SD/NVMe power-cut test."""
import argparse
from pathlib import Path
import runpy
import struct
import tempfile


format_copy = runpy.run_path(str(Path(__file__).with_name("mkfs-v7.py")))["format_copy"]


def make_fixture(output):
    first, sectors = 2048, 2048
    marker = b"OUROS-PI5-CUT-V1\0"
    mbr = bytearray(512)
    mbr[:len(marker)] = marker
    mbr[450] = 0xDA
    struct.pack_into("<II", mbr, 454, first, sectors)
    mbr[510:] = b"\x55\xaa"
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        base = Path(work) / "spare.img"
        with base.open("xb") as disk:
            disk.write(mbr)
            disk.truncate((first + sectors) * 512)
        format_copy(base, output, 32, (b"cut-fixture", b"OurOS spare transport recovery test\n"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="New regular .img file for a dedicated spare medium")
    args = parser.parse_args()
    try:
        make_fixture(args.output)
    except (OSError, ValueError) as error:
        parser.exit(1, f"Spare cut image: {error}\n")
    print(f"Created {args.output}")
