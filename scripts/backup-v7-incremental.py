"""Save and restore a verified chain of retained OurFS v7 snapshots."""
import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile

TOOLS = runpy.run_path(str(Path(__file__).with_name("recover-pi5.py")))
FORMAT = "OurFS-snapshot-chain-v1"
MAX_RECORD = 2 * 4096 + 80
MAX_MANIFEST = 64 * 1024 * 1024


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_chain(paths, resources):
    manifest_id = None
    objects = {}
    manifest = None
    for path in paths:
        archive = resources.enter_context(ZipFile(path))
        if archive.getinfo("manifest.json").file_size > MAX_MANIFEST:
            raise ValueError("Oversized snapshot manifest")
        raw = archive.read("manifest.json")
        manifest = json.loads(raw)
        if manifest["format"] != FORMAT or manifest["parent"] != manifest_id:
            raise ValueError("Snapshot chain is out of order or has the wrong parent")
        seen = {"manifest.json"}
        for member in archive.infolist():
            name = member.filename
            if name == "manifest.json":
                continue
            key = name.removeprefix("objects/")
            if (name in seen or name != "objects/" + key or len(key) != 64 or
                    key in objects or not 0 < member.file_size <= MAX_RECORD):
                raise ValueError("Invalid snapshot object inventory")
            seen.add(name)
            data = archive.read(member)
            if digest(data) != key or not data.endswith(b"\n"):
                raise ValueError(f"Damaged snapshot object {key}")
            objects[key] = archive, member
        if archive.namelist().count("manifest.json") != 1:
            raise ValueError("Duplicate snapshot manifest")
        for key in manifest["records"]:
            if key not in objects:
                raise ValueError(f"Missing snapshot object {key}")
        manifest_id = digest(raw)
    return manifest_id, manifest, objects


def save(image, snapshot, destination, parents, compiler):
    with ExitStack() as resources, tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        work = Path(tmp)
        parent, _, objects = read_chain(parents, resources)
        helper = TOOLS["compile_helper"](work, compiler)
        first, sectors = TOOLS["geometry"](image)
        staged = work / "snapshot.zip"
        with tempfile.TemporaryFile(dir=work) as records, ZipFile(staged, "x", ZIP_DEFLATED) as archive:
            subprocess.run([str(helper), "export", str(image.resolve()), str(first), str(sectors), snapshot],
                           stdout=records, check=True)
            records.seek(0)
            dataset = hashlib.sha256()
            order = []
            written = set(objects)
            for record in records:
                if len(record) > MAX_RECORD:
                    raise ValueError("Oversized logical record")
                key = digest(record)
                order.append(key)
                dataset.update(record)
                if key not in written:
                    archive.writestr("objects/" + key, record)
                    written.add(key)
            manifest = {"format": FORMAT, "parent": parent, "records": order,
                        "records_sha256": dataset.hexdigest(), "bytes": records.tell()}
            archive.writestr("manifest.json", json.dumps(manifest, separators=(",", ":")))
        with ExitStack() as verify:
            read_chain([*parents, staged], verify)
        TOOLS["publish"](staged, destination)
    return len(written) - len(objects)


def restore(paths, template, destination, compiler):
    with ExitStack() as resources, tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        work = Path(tmp)
        _, manifest, objects = read_chain(paths, resources)
        _, sectors = TOOLS["geometry"](template)
        limit = sectors * (2 * 512 + 64)
        archive_path = work / "full.zip"
        with ZipFile(archive_path, "x", ZIP_DEFLATED) as archive:
            size = 0
            dataset = hashlib.sha256()
            with archive.open("files.v7", "w", force_zip64=True) as member:
                for key in manifest["records"]:
                    source, entry = objects[key]
                    data = source.read(entry)
                    size += len(data)
                    if size > limit:
                        raise ValueError("Target data partition is too small")
                    dataset.update(data)
                    member.write(data)
            if size != manifest["bytes"] or dataset.hexdigest() != manifest["records_sha256"]:
                raise ValueError("Snapshot record stream failed verification")
            full = {"format": "OurFS-logical-v1", "bytes": size, "records_sha256": dataset.hexdigest()}
            archive.writestr("manifest.json", json.dumps(full))
        TOOLS["restore"](archive_path, template, destination, compiler)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--host-compiler", type=Path, required=True)
    commands = cli.add_subparsers(dest="operation", required=True)
    backup = commands.add_parser("save")
    backup.add_argument("image", type=Path)
    backup.add_argument("snapshot")
    backup.add_argument("archive", type=Path)
    backup.add_argument("--parent", type=Path, action="append", default=[])
    recover = commands.add_parser("restore")
    recover.add_argument("template", type=Path)
    recover.add_argument("destination", type=Path)
    recover.add_argument("chain", nargs="+", type=Path)
    args = cli.parse_args()
    if args.operation == "save":
        added = save(args.image, args.snapshot, args.archive, args.parent, args.host_compiler)
        print(f"Saved snapshot with {added} new objects.")
    else:
        restore(args.chain, args.template, args.destination, args.host_compiler)
        print("Restored and independently reread the snapshot.")


if __name__ == "__main__":
    main()
