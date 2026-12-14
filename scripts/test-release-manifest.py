"""Prove the release verifier rejects changed archives and substituted kernels."""
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import sys
import tempfile
from zipfile import ZipFile

TOOLS = runpy.run_path(str(Path(__file__).with_name("release-manifest.py")))
PACKAGES = runpy.run_path(str(Path(__file__).with_name("test-release-package.py")))["PACKAGES"]


def boot_regressions(source, record, work):
    fat = TOOLS["FAT"]
    with ZipFile(source) as archive:
        disk = Path(archive.extract(record["disk"], work))
    with disk.open("r+b") as stream:
        slot = fat["partition"](fat["read"](stream, 0), 0)
        boot = fat["Fat"](stream, *slot[1:])
        notes = record["schema"] >= 3
        required = TOOLS["native_inventory"](boot, "riscv64", notes=notes)
        assert "LIB/LIBUOS.SO" in required

        def reject_sector(lba, offset, patch, expected):
            saved = fat["read"](stream, lba)
            modified = saved.copy()
            modified[offset:offset+len(patch)] = patch
            fat["write"](stream, lba, modified)
            try:
                TOOLS["native_inventory"](boot, "riscv64", notes=notes)
            except ValueError as exc:
                if expected not in str(exc):
                    raise
            else:
                raise AssertionError(f"accepted {expected}")
            finally:
                fat["write"](stream, lba, saved)

        hello, _ = boot.find(b"HELLO   ELF")
        reject_sector(boot.cluster(hello), 18, bytes([62, 0]), "architecture differs")
        abi, _ = boot.find(TOOLS["SDK_MARKER"])
        reject_sector(boot.cluster(abi), len("OurOS SDK="), b"9", "SDK ABI")
        for lba in boot.chain(2):
            block = fat["read"](stream, lba)
            for i in range(0, 512, 32):
                if block[i:i+11] == b"LIB        ":
                    directory = int.from_bytes(block[i+26:i+28],"little")
                    lib_lba = boot.cluster(directory)
                    row = fat["read"](stream, lib_lba)
                    offset = row.find(b"LIBUOS  SO ")
                    assert offset >= 0 and offset%32 == 0
                    library = int.from_bytes(row[offset+26:offset+28],"little")
                    reject_sector(boot.cluster(library), 48, b"\x04", "ABI flags differ")
                    if notes:
                        sectors = list(boot.chain(library))
                        elf = b"".join(fat["read"](stream, sector) for sector in sectors)
                        note = elf.index(TOOLS["NOTE"])
                        at = note + len(TOOLS["NOTE"]) + 4
                        sector, within = divmod(at, 512)
                        reject_sector(sectors[sector], within, b"\x09", "incompatible OurOS SDK ABI note")
                    reject_sector(lib_lba, offset, b"\xe5", "missing required runtime")
                    return
        raise AssertionError("missing LIB directory")


def main(directory):
    def package(target):
        (archive,) = directory.glob(f"**/{target}/{PACKAGES[target]}.zip")
        return archive, archive.with_suffix(".manifest.json")

    def reject(target, archive, manifest, work, error):
        with tempfile.TemporaryDirectory(dir=work) as raw:
            try:
                TOOLS["verify"](archive, manifest, target, Path(raw))
            except ValueError as exc:
                if error not in str(exc):
                    raise
            else:
                raise AssertionError(f"verification accepted {error}")

    source, manifest = package("riscv64")
    x86, _ = package("x86_64")
    record = json.loads(manifest.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(dir=directory) as raw:
        work = Path(raw)
        boot_regressions(source, record, work)
        copy = work / source.name
        altered = work / manifest.name
        shutil.copyfile(source, copy)
        with copy.open("r+b") as stream:
            prefix = stream.read(1)
            stream.seek(0)
            stream.write(bytes([prefix[0] ^ 1]))
        reject("riscv64", copy, manifest, work, "ZIP SHA-256")
        with ZipFile(source) as original, ZipFile(x86) as other, ZipFile(copy, "w") as dest:
            for name in original.namelist():
                reader = other if name == "kernel.elf" else original
                with reader.open(name) as src, dest.open(name, "w") as out:
                    shutil.copyfileobj(src, out)
        record["archive"]["sha256"] = TOOLS["sha"](copy)
        altered.write_text(json.dumps(record), encoding="utf-8")
        reject("riscv64", copy, altered, work, "ZIP member SHA-256")
        # Even a sidecar edited to bless the swapped ELF must pass format checks.
        with ZipFile(copy) as changed:
            with changed.open("kernel.elf") as substituted:
                record["payloads"]["kernel.elf"] = {"bytes": changed.getinfo("kernel.elf").file_size,
                                                    "sha256": hashlib.file_digest(substituted, "sha256").hexdigest()}
        altered.write_text(json.dumps(record), encoding="utf-8")
        reject("riscv64", copy, altered, work, "kernel ELF architecture differs")
        reject("x86_64", source, manifest, work, "invalid target")
    print("PASS: verified release sidecars reject a corrupted ZIP, a substituted kernel, a mixed application tree, a mismatched SDK or ELF ABI, and a missing runtime.")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
