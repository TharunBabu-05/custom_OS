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
    print("PASS: verified release sidecars reject a corrupted ZIP, a substituted kernel and the wrong architecture.")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
