"""Inject layout and release fixture errors into a temporary acceptance image."""
import argparse
import hashlib
from pathlib import Path
import runpy
import shutil
from tempfile import TemporaryDirectory
from zipfile import ZipFile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    ab = runpy.run_path(str(Path(__file__).with_name("image-rpi5-ab.py")))
    verify = ab["verify_acceptance"]
    sector = ab["SECTOR"]
    with TemporaryDirectory() as tmp:
        image = Path(tmp) / "test.img"
        with ZipFile(args.archive) as package:
            member, = (name for name in package.namelist() if name.lower().endswith(".img"))
            with package.open(member) as source, image.open("xb") as output:
                shutil.copyfileobj(source, output)
        verify(image)

        with image.open("rb") as disk:
            _, data, exchange, b = ab["image_partitions"](disk, ab["BOOT_LAYOUT"])
            shared, slot_b = (ab["Fat"](disk, *row[1:]) for row in (exchange, b))

            def file_offset(volume, name, offset):
                cluster, size = volume.find(name)
                assert 0 <= offset < size
                return list(volume.chain(cluster))[offset//sector]*sector + offset%sector

            root = ab["read"](disk, shared.first)
            state_row = next(i for i in range(0, sector, 32) if root[i:i+11] == b"SLOTSTATBIN")
            _, bundle_size = shared.find(b"REL2    ORB")
            sentinel_block = ab["u32"](ab["read"](disk, data[1]), 32) + 1
            defects = (
                (510, "MBR image"),
                (shared.first*sector+state_row, "missing b'SLOTSTATBIN'"),
                ((shared.start+2)*sector+48, "installer state mirrors differ"),
                ((shared.start+6)*sector+71, "volume label or FAT partition offset mismatch"),
                (data[1]*sector, "incompatible acceptance OurFS v7 layout"),
                ((data[1]+sentinel_block*8)*sector, "missing or damaged OurFS v7 acceptance sentinel"),
                (file_offset(slot_b, b"OUROS   IMG", 0), "A/B kernel mismatch"),
                (file_offset(shared, b"TRUST   TXT", 0), "TRUST.TXT fingerprint mismatch"),
                (file_offset(shared, b"REL2    ORB", 108), "signed files differ"),
                (file_offset(shared, b"REL2    ORB", bundle_size-1), "signature verification failed"),
            )

        def image_hash():
            with image.open("rb") as disk:
                return hashlib.file_digest(disk, "sha256").digest()

        baseline = image_hash()
        for offset, message in defects:
            with image.open("r+b") as disk:
                disk.seek(offset)
                original = disk.read(1)
                disk.seek(offset)
                disk.write(bytes((original[0] ^ 1,)))
            try:
                verify(image)
            except ValueError as error:
                if message not in str(error):
                    raise
            else:
                raise AssertionError(f"Corrupt image accepted, expected {message!r}")
            finally:
                with image.open("r+b") as disk:
                    disk.seek(offset)
                    disk.write(original)
        verify(image)
        assert image_hash() == baseline, "Verification modified the image"
        print(f"PASS: acceptance image and {len(defects)} layout, state, payload and signature rejection cases.")


if __name__ == "__main__":
    main()
