"""Prepare a separate signed boot candidate while preserving an offline OurFS disk."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
from zipfile import BadZipFile

ROOT = Path(__file__).resolve().parents[1]
INSTALL = runpy.run_path(str(ROOT / "scripts/install-pi5.py"))
FAT = INSTALL["RECOVERY"]["AB"]
VERIFY_DATA = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))["verify_image"]
SECTOR = 512


def range_digest(stream, first, sectors):
    stream.seek(first * SECTOR)
    digest = hashlib.sha256()
    remaining = sectors * SECTOR
    while remaining:
        chunk = stream.read(min(INSTALL["CHUNK"], remaining))
        if not chunk:
            raise ValueError("disk range ended early")
        digest.update(chunk)
        remaining -= len(chunk)
    return digest.hexdigest()


def stage(current, archive, manifest, signature, key, profile, output, compiler):
    if profile not in ("aarch64", "x86_64", "riscv64") or output.exists() or not current.is_file():
        raise ValueError("use a regular offline disk and a new output directory for a supported target")
    output = output.absolute()
    with tempfile.TemporaryDirectory(dir=output.parent) as raw:
        directory = Path(raw)
        release, factory, manifest_sha = INSTALL["authenticated_release"](archive, manifest, signature, key, profile, directory)
        INSTALL["release_layout"](factory, profile)
        staged = directory / "candidate"
        staged.mkdir()
        disk = staged / "disk.img"
        with current.open("rb") as base, factory.open("rb") as signed:
            before = os.fstat(base.fileno())
            original = FAT["image_partitions"](base, INSTALL["REGULAR_LAYOUT"])
            incoming = FAT["image_partitions"](signed, INSTALL["REGULAR_LAYOUT"])
            if original[0] != incoming[0] or original[1][1] != incoming[1][1]:
                raise ValueError("boot geometry differs from the installed layout")
            shell = FAT["Fat"](base, *original[0][1:]).contents(b"SHELL   ELF", 4*1024*1024)
            if INSTALL["MANIFEST"]["elf_machine"](shell) != INSTALL["MANIFEST"]["MACHINES"][profile]:
                raise ValueError("installed root architecture differs from candidate")
            data_digest = range_digest(base, *original[1][1:])
            base.seek(0)
            source_digest = hashlib.file_digest(base, "sha256").hexdigest()
            expected_boot = range_digest(signed, *incoming[0][1:])
            base.seek(0)
            with disk.open("xb+") as target:
                shutil.copyfileobj(base, target)
                target.flush()
                target.seek(0)
                if hashlib.file_digest(target, "sha256").hexdigest() != source_digest:
                    raise ValueError("installed image changed during staging")
                start, sectors = incoming[0][1:]
                FAT["copy_slot"](signed, target, start, start, sectors)
                target.flush()
                os.fsync(target.fileno())
                if (FAT["image_partitions"](target, INSTALL["REGULAR_LAYOUT"]) != original or
                        range_digest(target, *original[1][1:]) != data_digest or
                        range_digest(target, start, sectors) != expected_boot):
                    raise ValueError("candidate boot or data readback differs")
            after = os.fstat(base.fileno())
            if (before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (
                    after.st_size, after.st_mtime_ns, after.st_ctime_ns):
                raise ValueError("installed image changed during staging")
        VERIFY_DATA(disk, compiler)
        with current.open("rb") as latest:
            current_info = os.fstat(latest.fileno())
        if (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (
                current_info.st_dev, current_info.st_ino, current_info.st_size,
                current_info.st_mtime_ns, current_info.st_ctime_ns):
            raise ValueError("installed image changed before candidate publication")
        kernels = [name for name in release["payloads"] if name != release["disk"]]
        for name in kernels:
            (directory / name).rename(staged / name)
        report = {"status": "STAGED", "target": profile, "source": release["source"],
                  "manifest_sha256": manifest_sha, "source_image_sha256": source_digest,
                  "candidate_image_sha256": INSTALL["MANIFEST"]["sha"](disk),
                  "data_sha256": data_digest, "boot_sha256": expected_boot}
        (staged / "candidate.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        if output.exists():
            raise FileExistsError(output)
        staged.rename(output)
        return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=("aarch64", "x86_64", "riscv64"))
    for name in ("current", "archive", "manifest", "signature", "public-key", "output", "host-compiler"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(stage(args.current, args.archive, args.manifest, args.signature, args.public_key,
                               args.profile, args.output, args.host_compiler), indent=2))
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Stage release: {error}\n")


if __name__ == "__main__":
    main()
