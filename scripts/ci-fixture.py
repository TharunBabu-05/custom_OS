"""Seal and validate the Windows QEMU fixture components before guest boot."""

import argparse
import hashlib
import json
from pathlib import Path

IMAGE = "build/ci-fixture/disk.img"
APP_DIR = "build/apps"
KERNELS = ("handoff-test", "qemu_virt", "rpi_zero2w")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def members(root):
    paths = {IMAGE, "build/rpi5-header/ouros-rpi5.img"}
    for kernel in KERNELS:
        folder = root / "build" / kernel
        paths.update(path.relative_to(root).as_posix() for path in folder.glob("kernel.*"))
        if not (folder / "kernel.bin").is_file():
            raise ValueError(f"{kernel}: fixture kernel.bin missing")
    apps = {path.relative_to(root).as_posix() for path in (root / APP_DIR).glob("*.ELF")}
    for required in ("SHELL.ELF", "FSCHK.ELF", "TCPSRV.ELF"):
        if f"{APP_DIR}/{required}" not in apps:
            raise ValueError(f"application inventory missing {required}")
    return paths | apps


def seal(root, revision, run_id):
    return {"revision": revision, "run_id": run_id,
            "sha256": {name: digest(root / name) for name in sorted(members(root))}}


def verify(root, manifest, revision, run_id):
    if (manifest["revision"], manifest["run_id"]) != (revision, run_id):
        raise ValueError("fixture revision or workflow run differs from this job")
    expected = manifest["sha256"]
    actual = members(root)
    differences = actual.symmetric_difference(expected)
    if differences:
        raise ValueError(f"fixture component inventory mismatch: {', '.join(sorted(differences))}")
    for name in sorted(actual):
        if digest(root / name) != expected[name]:
            raise ValueError(f"fixture component SHA-256 mismatch: {name}")
    print(f"PASS: {len(actual)} fixture components verified at {revision}")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("operation", choices=("seal", "verify"))
    cli.add_argument("manifest", type=Path)
    cli.add_argument("--root", type=Path, default=Path.cwd())
    cli.add_argument("--revision", required=True)
    cli.add_argument("--run-id", required=True)
    args = cli.parse_args()
    try:
        if args.operation == "seal":
            args.manifest.write_text(json.dumps(seal(args.root, args.revision, args.run_id), indent=2) + "\n",
                                     encoding="utf-8")
        else:
            verify(args.root, json.loads(args.manifest.read_text(encoding="utf-8")), args.revision, args.run_id)
    except (OSError, ValueError, KeyError, TypeError) as error:
        cli.exit(1, f"CI fixture: {error}\n")


if __name__ == "__main__":
    main()
