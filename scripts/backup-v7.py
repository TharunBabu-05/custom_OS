"""Back up and restore a clean, offline OurOS v7 disk image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import stat
import subprocess
import tempfile
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile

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


def _backup(source, destination, compiler):
    with source.open("rb") as initial:
        before = os.fstat(initial.fileno())
    verify_image(source, compiler)
    with source.open("rb") as image, ZipFile(destination, "x", compression=ZIP_DEFLATED) as archive:
        current = os.fstat(image.fileno())
        if (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (
                current.st_dev, current.st_ino, current.st_size, current.st_mtime_ns, current.st_ctime_ns):
            raise ValueError("Source image changed during filesystem verification")
        digest = hashlib.sha256()
        size = 0
        with archive.open("disk.img", "w", force_zip64=True) as member:
            for data in chunks(image):
                digest.update(data)
                size += len(data)
                member.write(data)
        after = os.fstat(image.fileno())
        if (size != before.st_size or after.st_size != before.st_size or
                after.st_mtime_ns != before.st_mtime_ns or after.st_ctime_ns != before.st_ctime_ns):
            raise ValueError("Source image changed during backup")
        archive.writestr("manifest.json", json.dumps({
            "format": 1, "bytes": size, "sha256": digest.hexdigest(),
        }))
    with ZipFile(destination) as archive:
        with archive.open("disk.img") as image:
            if hashlib.file_digest(image, "sha256").hexdigest() != digest.hexdigest():
                raise ValueError("Archive readback differs from the source")


def _restore(source, destination, compiler):
    with ZipFile(source) as archive:
        if sorted(archive.namelist()) != ["disk.img", "manifest.json"]:
            raise ValueError("Unexpected backup members")
        if archive.getinfo("manifest.json").file_size > 1024:
            raise ValueError("Oversized backup manifest")
        manifest = json.loads(archive.read("manifest.json"))
        size = archive.getinfo("disk.img").file_size
        if (type(manifest.get("format")) is not int or manifest["format"] != 1 or
                type(manifest.get("bytes")) is not int or manifest["bytes"] != size or not size or size % 512):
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


def _verified_output(operation, source, destination, compiler):
    if destination.exists():
        raise ValueError("Destination already exists")
    with tempfile.TemporaryDirectory(prefix=".ouros-verified-", dir=destination.resolve().parent) as raw:
        staged = Path(raw) / "payload"
        operation(source, staged, compiler)
        with staged.open("rb+") as stream:
            os.fsync(stream.fileno())
        if os.name == "nt":
            staged.rename(destination)
        else:
            os.link(staged, destination)


def backup(source, destination, compiler):
    _verified_output(_backup, source, destination, compiler)


def restore(source, destination, compiler):
    _verified_output(_restore, source, destination, compiler)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("operation", choices=("backup", "restore"))
    cli.add_argument("source", type=Path)
    cli.add_argument("destination", type=Path)
    cli.add_argument("--host-compiler", type=Path, required=True)
    cli.add_argument("--recovery-key", type=Path, help="32-byte key generated by backup-crypto.mjs")
    args = cli.parse_args()
    operation = _backup if args.operation == "backup" else _restore
    try:
        if args.destination.exists():
            raise ValueError("Destination already exists")
        with tempfile.TemporaryDirectory(prefix=".ouros-backup-", dir=args.destination.resolve().parent) as raw:
            directory = Path(raw)
            staged = directory / "verified"
            source = args.source
            if args.recovery_key and args.operation == "restore":
                source = directory / "archive.zip"
                subprocess.run(["node", str(ROOT / "scripts/backup-crypto.mjs"), "open",
                                str(args.recovery_key), str(args.source), str(source)], check=True)
            operation(source, staged, args.host_compiler)
            if args.recovery_key and args.operation == "backup":
                subprocess.run(["node", str(ROOT / "scripts/backup-crypto.mjs"), "seal",
                                str(args.recovery_key), str(staged), str(args.destination)], check=True)
            else:
                with staged.open("rb+") as output:
                    os.fsync(output.fileno())
                if os.name == "nt":
                    os.rename(staged, args.destination)
                else:
                    os.link(staged, args.destination)
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, BadZipFile, subprocess.CalledProcessError) as error:
        cli.exit(1, f"backup-v7: {error}\n")
    print(f"PASS: {args.operation} verified. Whole-image preservation includes holes, ownership, and modes.")


if __name__ == "__main__":
    main()
