"""Back up and restore a clean, offline OurOS v7 disk image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import stat
from zipfile import ZIP_DEFLATED, ZipFile

ROOT = Path(__file__).resolve().parents[1]
CHUNK = 1024 * 1024


def verify_image(path, compiler):
    with path.open("rb") as image:
        info = os.fstat(image.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size % 512:
            raise ValueError("Expected a regular, sector-aligned disk image")
        layout = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
        first, _ = layout["data_partition"](image.read(512), info.st_size // 512)
        image.seek(first * 512)
        if image.read(8) != b"OUROSFV7":
            raise ValueError("The image does not contain OurFS v7")
    result = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))["fsck"](path, compiler)
    if "Journal empty." not in result:
        raise ValueError("Replay the journal and shut down the guest before making a backup")


def chunks(source):
    while data := source.read(CHUNK):
        yield data


def sparse(output):
    if os.name == "nt":
        import ctypes
        import msvcrt
        from ctypes import wintypes

        request = ctypes.WinDLL("kernel32", use_last_error=True).DeviceIoControl
        request.argtypes = (wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                            wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                            wintypes.LPVOID)
        request.restype = wintypes.BOOL
        returned = wintypes.DWORD()
        if not request(msvcrt.get_osfhandle(output.fileno()), 0x900C4, None, 0, None, 0,
                       ctypes.byref(returned), None):
            print("The Windows destination does not support sparse allocation. Logical holes are preserved.")


def backup(source, destination, compiler):
    verify_image(source, compiler)
    with source.open("rb") as image, ZipFile(destination, "x", compression=ZIP_DEFLATED) as archive:
        digest = hashlib.sha256()
        size = 0
        with archive.open("disk.img", "w", force_zip64=True) as member:
            for data in chunks(image):
                digest.update(data)
                size += len(data)
                member.write(data)
        archive.writestr("manifest.json", json.dumps({
            "format": 1, "bytes": size, "sha256": digest.hexdigest(),
        }))
    with ZipFile(destination) as archive:
        with archive.open("disk.img") as image:
            if hashlib.file_digest(image, "sha256").hexdigest() != digest.hexdigest():
                raise ValueError("Archive readback differs from the source")


def restore(source, destination, compiler):
    with ZipFile(source) as archive:
        if sorted(archive.namelist()) != ["disk.img", "manifest.json"]:
            raise ValueError("Unexpected backup members")
        if archive.getinfo("manifest.json").file_size > 1024:
            raise ValueError("Oversized backup manifest")
        manifest = json.loads(archive.read("manifest.json"))
        size = archive.getinfo("disk.img").file_size
        if manifest.get("format") != 1 or manifest.get("bytes") != size or size % 512:
            raise ValueError("Invalid backup geometry")
        with archive.open("disk.img") as image, destination.open("xb") as output:
            sparse(output)
            digest = hashlib.sha256()
            for data in chunks(image):
                digest.update(data)
                if data.count(0) == len(data):
                    output.seek(len(data), os.SEEK_CUR)
                else:
                    output.write(data)
            output.truncate()
            if digest.hexdigest() != manifest.get("sha256"):
                raise ValueError("Backup payload hash mismatch")
    with destination.open("rb") as image:
        if hashlib.file_digest(image, "sha256").hexdigest() != manifest["sha256"]:
            raise ValueError("Restored image readback hash mismatch")
    verify_image(destination, compiler)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("operation", choices=("backup", "restore"))
    cli.add_argument("source", type=Path)
    cli.add_argument("destination", type=Path)
    cli.add_argument("--host-compiler", type=Path, required=True)
    args = cli.parse_args()
    operation = backup if args.operation == "backup" else restore
    try:
        operation(args.source, args.destination, args.host_compiler)
    except (OSError, RuntimeError, ValueError) as error:
        cli.exit(1, f"backup-v7: {error}\n")
    print(f"PASS: {args.operation} verified. Whole-image preservation includes holes, ownership, and modes.")


if __name__ == "__main__":
    main()
