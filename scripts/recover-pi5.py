"""Inventory regular Pi images and move a logical v7 backup to a fresh disk image."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import struct
import subprocess
import tempfile
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parents[1]
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
REGULAR_LAYOUT = ((11, 12), (0xda,), (0, 11, 12), (0, 11, 12))
STATE_NAMES = ("steady", "staging", "trial", "recovered", "committing", "armed")
LIMITATIONS = ["Hard links, symlinks, timestamps and extended attributes are unavailable in this v7 format.",
               "Reflink and snapshot sharing are expanded into independent files.",
               "The archive contains private data, including accounts and keys when present. Keep it protected."]


def open_image(path, mode="rb"):
    if not path.is_file() or not stat.S_ISREG(path.stat().st_mode):
        raise ValueError("expected a regular disk image file")
    return path.open(mode)


def sha(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def publish(staged, destination):
    if os.name == "nt":
        staged.rename(destination)  # Windows refuses to replace an existing path.
    else:
        os.link(staged, destination)


def decode_state(data):
    if len(data) != 512 or data[:8] != b"OUROSBT1" or hashlib.sha256(data[:480]).digest() != data[480:]:
        raise ValueError("invalid installer state checksum or magic")
    version, state, gen, active, staged, pending, attempts, seq, staged_seq, error = struct.unpack_from(
        "<10I", data, 8)
    if (version != 1 or state >= len(STATE_NAMES) or not gen or not seq or active not in (1, 4)
            or staged not in (0, 1, 4) or pending not in (0, 1, 4) or attempts > 1 or data[112] > 2):
        raise ValueError("invalid installer state fields")
    if state in (2, 4, 5):
        if not pending or pending == active or pending != staged or staged_seq < seq:
            raise ValueError("inconsistent pending slot or sequence")
        if (state == 4 and attempts) or (state == 5 and not attempts):
            raise ValueError("inconsistent pending attempts")
    elif pending or attempts or (state == 1 and (not staged or staged == active or staged_seq <= seq)):
        raise ValueError("unexpected pending state or invalid staging sequence")
    return {"state": STATE_NAMES[state], "generation": gen, "active_slot": active, "active_sequence": seq,
            "pending_slot": pending or None, "pending_sequence": staged_seq if pending else None,
            "staged_slot": staged or None, "staged_sequence": staged_seq, "attempts": attempts,
            "last_error": error, "active_sha256": data[48:80].hex(),
            "staged_sha256": data[80:112].hex(), "migration": data[112]}


def data_format(image, start):
    if AB["read"](image, 1)[:8] == b"OURCRYP1":
        return {"format": "OurFS-Crypt"}
    header = AB["read"](image, start)
    if header[:8] == b"OUROSFV7":
        features, = struct.unpack_from("<Q", header, 64)
        return {"format": "OurFS v7", "features": features}
    if header[:8] == b"OUROSE06":
        return {"format": "OurOS extents v6"}
    if header[:8] == b"OUROSDAT":
        version, = struct.unpack_from("<I", header, 8)
        return {"format": f"OurOS {'extents' if version == 5 else 'snapshot'} v{version}"}
    return {"format": "unrecognized", "magic_hex": header[:8].hex()}


def inventory(path):
    with open_image(path) as image:
        rows = AB["image_partitions"](image, AB["BOOT_LAYOUT"])
        slots = {}
        for partition in (1, 4):
            boot = AB["Fat"](image, *rows[partition-1][1:])
            slots[partition] = hashlib.sha256(boot.contents(b"OUROS   IMG", 32*1024*1024)).hexdigest()
        exchange = AB["Fat"](image, *rows[2][1:])
        records = {}
        copies = {}
        for origin, load in (
            ("reserved_2", lambda: AB["read"](image, exchange.start+2)),
            ("reserved_3", lambda: AB["read"](image, exchange.start+3)),
            ("SLOTSTAT.BIN", lambda: exchange.contents(b"SLOTSTATBIN", 512)),
        ):
            try:
                raw = bytes(load())
                state = decode_state(raw)
            except ValueError as error:
                copies[origin] = {"error": str(error)}
                continue
            gen = state["generation"]
            if gen in records and records[gen][0] != raw:
                raise ValueError(f"conflicting slot state at generation {gen}")
            records[gen] = raw, state
            copies[origin] = {"generation": gen}
        if not records:
            raise ValueError(f"no valid installer state: {copies}")
        state = records[max(records)][1]
        if slots[state["active_slot"]] != state["active_sha256"]:
            raise ValueError("active installer digest differs from its boot slot")
        if state["pending_slot"] and slots[state["pending_slot"]] != state["staged_sha256"]:
            raise ValueError("pending installer digest differs from its boot slot")
        auto = AB["Fat"](image, *rows[0][1:]).contents(b"AUTOBOOTTXT", 512).decode("ascii")
        selector = re.fullmatch(r"\[all\]\s+tryboot_a_b=1\s+boot_partition=([14])\s+"
                                r"\[tryboot\]\s+boot_partition=([14])\s*", auto)
        if not selector or selector[1] == selector[2]:
            raise ValueError("invalid A/B firmware selector")
        allowed = {state["active_slot"]}
        if state["state"] == "committing":
            allowed.add(state["pending_slot"])
        if int(selector[1]) not in allowed:
            raise ValueError("firmware selector differs from installer state")
        return {"partitions": [{"partition": i, "type": kind, "first_lba": first, "sectors": size}
                               for i, (kind, first, size) in enumerate(rows, 1)],
                "slot_sha256": slots, "firmware_selector": {"normal": int(selector[1]), "trial": int(selector[2])},
                "installer": state, "state_copies": copies, "data": data_format(image, rows[1][1])}


def geometry(path):
    with open_image(path) as image:
        return AB["image_partitions"](image, REGULAR_LAYOUT)[1][1:]


def target_inventory(fixtures):
    if fixtures:
        rows = []
        for path in fixtures:
            resolved = path.resolve(strict=True)
            with open_image(resolved) as stream:
                info = os.fstat(stream.fileno())
            rows.append({"id": str(resolved), "path": resolved, "bytes": info.st_size,
                         "system": False, "file_key": (info.st_dev, info.st_ino)})
        return rows
    if os.name != "nt":
        raise ValueError("live disk inventory requires Windows; supply regular --fixture images")
    command = ("ConvertTo-Json -InputObject @(Get-Disk -ErrorAction Stop | "
               "Select-Object Number,UniqueId,Size,IsBoot,IsSystem) -Compress")
    result = subprocess.run(["powershell", "-NoProfile", "-Command", command],
                            check=True, capture_output=True, text=True)
    return [{"id": disk["UniqueId"].strip(), "path": Path(r"\\.\PhysicalDrive"+str(disk["Number"])),
             "bytes": disk["Size"], "system": disk["IsBoot"] or disk["IsSystem"]}
            for disk in json.loads(result.stdout) if disk.get("UniqueId") and disk["UniqueId"].strip()]


def preflight(image, expected, fixtures, target_id, readback):
    if not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise ValueError("expected a manifest image SHA-256")
    with open_image(image) as source:
        rows = AB["image_partitions"](source, AB["BOOT_LAYOUT"])
        info = os.fstat(source.fileno())
        source.seek(0)
        if sha(source) != expected:
            raise ValueError("source image hash differs from the manifest")
    candidates = target_inventory(fixtures)
    selected = [row for row in candidates if row["id"] == target_id]
    if not target_id or len(selected) != 1:
        raise ValueError("select exactly one target by ID; " +
                         ", ".join(f"{row['id']} ({row['bytes']} bytes)" for row in candidates))
    row = selected[0]
    if row["system"]:
        raise ValueError("target is the Windows system or boot disk")
    if row["bytes"] < info.st_size or row["bytes"] % 512:
        raise ValueError("target is undersized or has invalid geometry")
    if row.get("file_key") == (info.st_dev, info.st_ino):
        raise ValueError("source and target are the same file")
    with row["path"].open("rb") as target:
        if fixtures:
            current = os.fstat(target.fileno())
            if (current.st_dev, current.st_ino, current.st_size) != (*row["file_key"], row["bytes"]):
                raise ValueError("fixture changed during selection")
        elif target_inventory(()) != candidates:
            raise ValueError("Windows disk inventory changed during selection")
        first = target.read(512)
        if len(first) != 512:
            raise ValueError("could not read target sector zero")
        result = {"target_id": target_id, "target_bytes": row["bytes"], "image_sha256": expected,
                  "image_bytes": info.st_size, "image_partitions": len(rows),
                  "target_first_sector_sha256": hashlib.sha256(first).hexdigest(),
                  "target_mbr_signature": first[510:] == b"\x55\xaa"}
        if readback:
            target.seek(0)
            digest = hashlib.sha256()
            remaining = info.st_size
            while remaining:
                data = target.read(min(remaining, 1024*1024))
                if not data:
                    raise ValueError("target readback was truncated")
                digest.update(data)
                remaining -= len(data)
            if digest.hexdigest() != expected:
                raise ValueError("target readback differs from the release image")
            result["readback"] = "PASS"
    return result


def compile_helper(work, compiler):
    helper = work / "v7-file-transfer.exe"
    subprocess.run([str(compiler.resolve()), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Iinclude", "scripts/v7-file-transfer.c", "filesystem/ourfs_v7.c",
                    "drivers/storage/block.c", "lib/sha256.c", "lib/compress.c", "-o", str(helper)], cwd=ROOT, check=True)
    return helper


def transfer(helper, operation, image, stream):
    first, sectors = geometry(image)
    if operation == "export":
        with open_image(image) as disk:
            if data_format(disk, first)["format"] != "OurFS v7":
                raise ValueError("file export requires an unencrypted checked OurFS v7 volume")
    subprocess.run([str(helper), operation, str(image.resolve()), str(first), str(sectors)],
                   **({"stdout": stream} if operation == "export" else {"stdin": stream}), check=True)


def grow(source, destination, data_mib, compiler):
    checker = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))["verify_image"]
    checker(source, compiler)
    with open_image(source) as original:
        size = os.fstat(original.fileno()).st_size
        mbr = bytearray(original.read(512))
        first, old_sectors = FORMAT["data_partition"](mbr, size//512)
        original.seek(first*512)
        header = bytearray(original.read(512))
    sectors = data_mib*2048
    if sectors <= old_sectors or first+sectors > size//512:
        raise ValueError("growth requires adjacent unallocated sectors inside the image")
    entry = next(i for i in range(446, 510, 16) if mbr[i+4] == 0xda)
    struct.pack_into("<I", mbr, entry+12, sectors)
    FORMAT["data_partition"](mbr, size//512)
    blocks, _, bitmap, data = struct.unpack_from("<4Q", header, 8)
    new_blocks = sectors//8
    bitmap_blocks = (new_blocks+32767)//32768
    inodes = struct.unpack_from("<Q", header, 16)[0]
    inode_count = struct.unpack_from("<Q", header, 40)[0]
    if (blocks*8 > old_sectors or bitmap+bitmap_blocks > data or
            (inodes < bitmap+bitmap_blocks and bitmap < inodes+inode_count)):
        raise ValueError("growth exceeds existing allocation-bitmap space; use backup and rebuild")
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        staged = Path(tmp)/"grown.img"
        shutil.copyfile(source, staged)
        with staged.open("r+b") as disk:
            # Clear any stale bits beyond the old logical end, preserving every old allocation.
            at = (first+bitmap*8)*512+blocks//8
            disk.seek(at)
            low = disk.read(1)[0] & ((1 << (blocks%8))-1)
            disk.seek(at)
            disk.write(bytes([low])+bytes(bitmap_blocks*4096-blocks//8-1))
            struct.pack_into("<Q", header, 8, new_blocks)
            disk.seek(first*512)
            disk.write(header)
            disk.seek(0)
            disk.write(mbr)
            disk.flush()
            os.fsync(disk.fileno())
        checker(staged, compiler)
        publish(staged, destination)
    return {"old_blocks": blocks, "grown_blocks": new_blocks}


def upgrade_wide_files(source, destination, compiler):
    checked, path_cow, wide_files = 1, 4, 32
    if os.path.lexists(destination):
        raise ValueError("destination already exists")
    backup_tools = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))
    checker = backup_tools["verify_image"]
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        staged = Path(tmp) / "wide.img"
        with open_image(source) as original, staged.open("xb") as disk:
            before = os.fstat(original.fileno())
            first, _ = FORMAT["data_partition"](original.read(512), before.st_size // 512)
            if before.st_size % 512:
                raise ValueError("expected a sector-aligned source image")
            original.seek(first * 512)
            header = original.read(512)
            if len(header) != 512 or header[:8] != b"OUROSFV7":
                raise ValueError("expected an OurFS v7 data partition")
            features = struct.unpack_from("<Q", header, 64)[0]
            if not features & checked or features & wide_files:
                raise ValueError("upgrade requires a checked v7 volume without wide-file support")
            backup_tools["sparse"](disk)
            original.seek(0)
            for chunk in backup_tools["chunks"](original):
                if chunk.count(0) == len(chunk):
                    disk.seek(len(chunk), os.SEEK_CUR)
                else:
                    disk.write(chunk)
            size = disk.tell()
            disk.truncate()
            after = os.fstat(original.fileno())
            if size != before.st_size or (before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (
                    after.st_size, after.st_mtime_ns, after.st_ctime_ns):
                raise ValueError("source image changed during upgrade")
        checker(staged, compiler)
        upgraded = features | path_cow | wide_files
        with staged.open("r+b") as disk:
            disk.seek(first * 512 + 64)
            disk.write(struct.pack("<Q", upgraded))
            disk.flush()
            os.fsync(disk.fileno())
        checker(staged, compiler)
        publish(staged, destination)
    return {"previous_features": features, "features": upgraded, "volume_lba": first}


def logical_members(zipped):
    if sorted(zipped.namelist()) != ["files.v7", "manifest.json"] or zipped.getinfo("manifest.json").file_size > 8192:
        raise ValueError("unexpected logical archive members")
    manifest = json.loads(zipped.read("manifest.json"))
    records = zipped.getinfo("files.v7")
    if (manifest["format"] != "OurFS-logical-v1" or type(manifest["bytes"]) is not int or
            not 0 < manifest["bytes"] == records.file_size or
            not re.fullmatch(r"[0-9a-f]{64}", manifest["records_sha256"])):
        raise ValueError("invalid backup format, length or digest")
    return manifest, records


def selected_restore(archive, template, destination, compiler, source_path, target_path):
    for path in (source_path, target_path):
        if ("\0" in path or not path.startswith("/") or
                any(part in ("", ".", "..") for part in path[1:].split("/"))):
            raise ValueError("select a canonical non-root path")
    source_name, target_name = (os.fsencode(path) for path in (source_path,target_path))
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp, ZipFile(archive) as zipped:
        work = Path(tmp)
        manifest, records = logical_members(zipped)
        _, sectors = geometry(template)
        limit = sectors*(2*512+64)
        digest = hashlib.sha256()
        found = False
        take = False
        with zipped.open(records) as stream, tempfile.TemporaryFile(dir=work) as selected:
            while line := stream.readline(8300):
                if not line.endswith(b"\n"):
                    raise ValueError("invalid backup record size")
                digest.update(line)
                if line.startswith((b"D ", b"F ")):
                    header, encoded = line.rstrip(b"\n").rsplit(b" ",1)
                    path = bytes.fromhex(encoded.decode("ascii"))
                    if (b"\0" in path or not path.startswith(b"/") or (path != b"/" and
                            any(part in (b"", b".", b"..") for part in path[1:].split(b"/")))):
                        raise ValueError("invalid path in backup records")
                    take = path == source_name or path.startswith(source_name+b"/")
                    found |= path == source_name
                    if take:
                        mapped = target_name+path[len(source_name):]
                        selected.write(header+b" "+mapped.hex().encode()+b"\n")
                elif take:
                    selected.write(line)
                if selected.tell() > limit:
                    raise ValueError("target data partition is too small for selected records")
            if not found or digest.hexdigest() != manifest["records_sha256"]:
                raise ValueError("selected path missing or backup checksum mismatch")
            helper = compile_helper(work, compiler)
            staged = work/"selected.img"
            shutil.copyfile(template, staged)
            geometry_args = list(map(str,geometry(staged)))
            selected.seek(0)
            expected = sha(selected)
            selected.seek(0)
            subprocess.run([str(helper),"import",str(staged),*geometry_args],stdin=selected,check=True)
            with tempfile.TemporaryFile(dir=work) as observed:
                subprocess.run([str(helper),"export-path",str(staged),*geometry_args,target_path],
                               stdout=observed,check=True)
                observed.seek(0)
                if sha(observed) != expected:
                    raise ValueError("selected restore differs from the backup records")
            publish(staged,destination)
    return {"source": source_path, "restored_as": target_path, "records_sha256": expected}


def backup(image, archive, compiler):
    with tempfile.TemporaryDirectory(dir=archive.parent) as tmp:
        work = Path(tmp)
        helper = compile_helper(work, compiler)
        with tempfile.TemporaryFile(dir=work) as records:
            transfer(helper, "export", image, records)
            count = records.tell()
            records.seek(0)
            manifest = {"format": "OurFS-logical-v1", "bytes": count, "records_sha256": sha(records),
                        "limitations": LIMITATIONS}
            records.seek(0)
            staged = work / "archive.zip"
            with ZipFile(staged, "x", compression=ZIP_DEFLATED) as zipped:
                zipped.writestr("manifest.json", json.dumps(manifest, indent=2))
                with zipped.open("files.v7", "w", force_zip64=True) as member:
                    shutil.copyfileobj(records, member)
            with ZipFile(staged) as zipped, zipped.open("files.v7") as member:
                if sha(member) != manifest["records_sha256"]:
                    raise ValueError("archive readback failed")
            publish(staged, archive)
    return manifest


def copy_boot_layout(template, destination):
    first, sectors = geometry(template)
    with open_image(template) as src, destination.open("xb") as dst:
        stop = first*512
        while stop:
            block = src.read(min(stop, 1024*1024))
            if not block:
                raise ValueError("truncated source layout")
            dst.write(block)
            stop -= len(block)
        end = (first+sectors)*512
        src.seek(end)
        dst.seek(end)
        shutil.copyfileobj(src, dst)
        dst.truncate(src.tell())


def restore(archive, template, destination, compiler):
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        work = Path(tmp)
        helper = compile_helper(work, compiler)
        with ZipFile(archive) as zipped, tempfile.TemporaryFile(dir=work) as records:
            manifest, member = logical_members(zipped)
            _, sectors = geometry(template)
            if manifest["bytes"] > sectors*(2*512+64):
                raise ValueError("target data partition is too small for the backup records")
            with zipped.open(member) as payload:
                shutil.copyfileobj(payload, records)
            records.seek(0)
            if sha(records) != manifest["records_sha256"]:
                raise ValueError("backup namespace or payload digest differs")
            output = work / "restored.img"
            copy_boot_layout(template, output)
            records.seek(0)
            transfer(helper, "restore", output, records)
            with tempfile.TemporaryFile(dir=work) as reread:
                transfer(helper, "export", output, reread)
                reread.seek(0)
                if sha(reread) != manifest["records_sha256"]:
                    raise ValueError("restored namespace, metadata, holes or payload differ from backup")
            publish(output, destination)
    return manifest


def rebuild(archive, boot_template, destination, compiler, data_mib):
    """Provision fresh A/B slots and an independently sized v7 partition."""
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        work = Path(tmp)
        base = work / "sized.img"
        slots = work / "slots.img"
        FORMAT["format_copy"](boot_template, base, 32, data_mib=data_mib,
                              path_cow=True, large_index=True)
        AB["generate"](base, slots, acceptance=True)
        manifest = restore(archive, slots, destination, compiler)
    return manifest


def factory_reset(source, archive, manifest, signature, public_key, backup_path, destination, compiler):
    """Preserve an exact recoverable image and create a separate signed factory image."""
    if backup_path.exists() or destination.exists() or backup_path.resolve() == destination.resolve():
        raise ValueError("backup and reset destination must be different new files")
    # A damaged installer journal can be the reason for a reset. Require a
    # valid A/B partition layout, but preserve the diagnostic and all bytes.
    try:
        original = inventory(source)
    except ValueError as error:
        with open_image(source) as stream:
            rows = AB["image_partitions"](stream, AB["BOOT_LAYOUT"])
            original = {"inventory_error": str(error), "data": data_format(stream, rows[1][1])}
    original_hash = sha_image(source)
    installer = runpy.run_path(str(ROOT / "scripts/install-pi5.py"))
    backups = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))
    with tempfile.TemporaryDirectory(dir=destination.parent) as raw:
        work = Path(raw)
        signed = work / "factory.manifest.json"
        signed.write_bytes(manifest.read_bytes())
        installer["verify_signature"](signed, signature, public_key)
        factory = installer["MANIFEST"]["verify"](archive, signed, "pi5", work)
        image = work / factory["disk"]
        AB["verify_acceptance"](image)
        backups["verify_image"](image, compiler)
        # Publish a full verified backup before creating the reset artifact.
        staged_backup = work / "original.zip"
        restored = work / "restored.img"
        backups["backup"](source, staged_backup, compiler)
        backups["restore"](staged_backup, restored, compiler)
        if sha_image(restored) != original_hash or sha_image(source) != original_hash:
            raise ValueError("source changed or backup recovery differs")
        # Copy through a staging file on the backup destination volume.
        with tempfile.TemporaryDirectory(dir=backup_path.parent) as backup_work:
            local = Path(backup_work) / "verified.zip"
            shutil.copyfile(staged_backup, local)
            if sha_image(local) != sha_image(staged_backup):
                raise ValueError("backup copy failed verification")
            publish(local, backup_path)
        expected = factory["payloads"][factory["disk"]]["sha256"]
        if sha_image(image) != expected:
            raise ValueError("factory image changed")
        publish(image, destination)
    return {"status": "FACTORY IMAGE READY", "source_sha256": original_hash,
            "source_inventory": original, "backup_sha256": sha_image(backup_path),
            "reset_sha256": expected, "reset_inventory": inventory(destination),
            "physical_reset": "PENDING"}


def sha_image(path):
    with open_image(path) as stream:
        return sha(stream)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("inventory").add_argument("image", type=Path)
    check = commands.add_parser("preflight")
    check.add_argument("image", type=Path)
    check.add_argument("--image-sha256", required=True)
    check.add_argument("--target-id")
    check.add_argument("--fixture", type=Path, action="append", default=[])
    check.add_argument("--readback", action="store_true")
    export = commands.add_parser("export")
    export.add_argument("image", type=Path)
    export.add_argument("archive", type=Path)
    export.add_argument("--host-compiler", type=Path, required=True)
    install = commands.add_parser("restore")
    for name in ("archive", "template", "destination"):
        install.add_argument(name, type=Path)
    install.add_argument("--host-compiler", type=Path, required=True)
    install.add_argument("--select", nargs=2, metavar=("SOURCE_PATH","TARGET_PATH"))
    growth = commands.add_parser("grow")
    growth.add_argument("source", type=Path)
    growth.add_argument("destination", type=Path)
    growth.add_argument("--data-mib", type=int, required=True)
    growth.add_argument("--host-compiler", type=Path, required=True)
    upgrade = commands.add_parser("upgrade-wide-files", help="Copy and upgrade a checked v7 disk image")
    upgrade.add_argument("source", type=Path)
    upgrade.add_argument("destination", type=Path)
    upgrade.add_argument("--host-compiler", type=Path, required=True)
    blank = commands.add_parser("rebuild")
    for name in ("archive", "template", "destination"):
        blank.add_argument(name, type=Path)
    blank.add_argument("--host-compiler", type=Path, required=True)
    blank.add_argument("--data-mib", type=int, required=True)
    reset = commands.add_parser("factory-reset")
    for name in ("source", "archive", "manifest", "signature", "public_key", "backup", "destination"):
        reset.add_argument(name, type=Path)
    reset.add_argument("--host-compiler", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.action == "inventory":
            result = inventory(args.image)
        elif args.action == "preflight":
            result = preflight(args.image, args.image_sha256, args.fixture, args.target_id, args.readback)
        elif args.action == "export":
            result = backup(args.image, args.archive, args.host_compiler)
        elif args.action == "restore":
            result = (selected_restore(args.archive, args.template, args.destination, args.host_compiler, *args.select)
                      if args.select else restore(args.archive, args.template, args.destination, args.host_compiler))
        elif args.action == "factory-reset":
            result = factory_reset(args.source, args.archive, args.manifest, args.signature, args.public_key,
                                   args.backup, args.destination, args.host_compiler)
        elif args.action == "grow":
            result = grow(args.source,args.destination,args.data_mib,args.host_compiler)
        elif args.action == "upgrade-wide-files":
            result = upgrade_wide_files(args.source, args.destination, args.host_compiler)
        else:
            result = rebuild(args.archive, args.template, args.destination, args.host_compiler, args.data_mib)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Pi recovery: {error}\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
