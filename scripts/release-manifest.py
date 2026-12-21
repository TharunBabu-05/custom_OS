"""Create or check a detached release manifest and extract verified ZIP members."""
import argparse
import hashlib
import json
from pathlib import Path, PureWindowsPath
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
from zipfile import BadZipFile, ZipFile

ROOT = Path(__file__).resolve().parents[1]
INPUTS = (".gitattributes", "LICENSE", "arch", "boards", "boot", "drivers", "filesystem",
          "include", "kernel", "lib", "linker", "network", "scripts", "tests", "user")
MACHINES = {"aarch64": 183, "riscv64": 243, "x86_64": 62}
TARGETS = ("pi5", *MACHINES)
FAT = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
HEX = re.compile(r"[0-9a-f]{64}\Z")
NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,119}\Z")


def safe_filename(name):
    return bool(NAME.fullmatch(name) and not name.endswith(".") and not PureWindowsPath(name).is_reserved())


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT), *args])


def source_snapshot():
    names = git("ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", *INPUTS)
    digest = hashlib.sha256()
    for name in sorted(set(names.split(b"\0")) - {b""}):
        path = ROOT / name.decode("utf-8")
        if path.is_file():
            # Hash the bytes the compiler and packaging scripts actually see.
            digest.update(name + b"\0" + bytes.fromhex(sha(path)))
    revision = git("rev-parse", "HEAD").decode().strip()
    return {"revision": revision, "inputs_sha256": digest.hexdigest(),
            "working_tree_modified": bool(git("status", "--porcelain", "--", *INPUTS))}


def elf_machine(header):
    if len(header) < 64 or header[:6] != b"\x7fELF\x02\x01":
        raise ValueError("expected a little-endian ELF64")
    return struct.unpack_from("<H", header, 18)[0]


VERSIONS = dict(re.findall(r"^#define (OUROS_\w+_VERSION) (\d+)$",
                          (ROOT / "include/sdk_version.h").read_text(), re.M))
SDK_VERSION = int(VERSIONS["OUROS_SDK_VERSION"])
SYSCALL_ABI = int(VERSIONS["OUROS_SYSCALL_ABI_VERSION"])
SDK_MARKER = b"SDKABI  TXT"
BUILD_RECORD = b"BLDINFO JSN"
NOTE = struct.pack("<III8s", 6, 12, 0x4f555301, b"OurOS\0")
REQUIRED = {
    "aarch64": {"SHELL.ELF": 2, "LIB/LIBC.SO": 3, "LD-OUROS.SO": 3},
    "riscv64": {"SHELL.ELF": 2, "LIB/LIBUOS.SO": 3},
    "x86_64": {"SHELL.ELF": 2},
}


def sdk_marker(arch):
    # The text marker is part of the legacy schema-two format.
    return f"OurOS SDK=1 syscall-abi=1 arch={arch}\n".encode("ascii")


def require_sdk_note(elf, name):
    elf_machine(elf)
    offset = struct.unpack_from("<Q", elf, 32)[0]
    size, count = struct.unpack_from("<HH", elf, 54)
    if offset < 64 or size != 56 or not 1 <= count <= 64 or offset + size*count > len(elf):
        raise ValueError(f"invalid ELF program table: {name}")
    notes = []
    for at in range(offset, offset + size*count, size):
        kind, flags, start, _, _, length = struct.unpack_from("<IIQQQQ", elf, at)
        if kind != 1 or flags & 2:
            continue
        end = start + length
        if end > len(elf):
            raise ValueError(f"invalid ELF load range: {name}")
        at = elf.find(NOTE, start, end)
        while at != -1:
            if at % 4 == 0 and at + len(NOTE) + 12 <= end:
                notes.append(struct.unpack_from("<III", elf, at + len(NOTE)))
            at = elf.find(NOTE, at + len(NOTE), end)
    if notes != [(1, SDK_VERSION, SYSCALL_ABI)]:
        raise ValueError(f"missing, duplicate or incompatible OurOS SDK ABI note: {name}")


def native_inventory(boot, arch, notes=False):
    if boot.contents(SDK_MARKER, limit=128) != sdk_marker(arch):
        raise ValueError("boot SDK ABI or architecture mismatch")
    native = {}
    visited = set()

    def directory(cluster, prefix):
        if len(prefix.split("/")) > 16:
            raise ValueError("boot directory depth limit exceeded")
        for lba in boot.chain(cluster):
            if lba in visited:
                raise ValueError("reused boot directory cluster")
            visited.add(lba)
            data = FAT["read"](boot.file, lba)
            for offset in range(0, 512, 32):
                row = data[offset:offset+32]
                attr = row[11]
                if not row[0]:
                    return
                if row[0] in (0xe5, 0x2e) or attr & 8:
                    continue
                base = row[:8].decode("ascii").rstrip()
                ext = row[8:11].decode("ascii").rstrip()
                name = prefix + base + ("." + ext if ext else "")
                first = (struct.unpack_from("<H", row, 20)[0] << 16) | struct.unpack_from("<H", row, 26)[0]
                if attr & 16:
                    directory(first, name + "/")
                    continue
                size = FAT["u32"](row, 28)
                header = FAT["read"](boot.file, boot.cluster(first)) if size >= 64 else b""
                if ext not in ("ELF", "SO") and header[:4] != b"\x7fELF":
                    continue
                if name in native or elf_machine(header) != MACHINES[arch]:
                    raise ValueError(f"boot ELF architecture differs from {arch}: {name}")
                kind = struct.unpack_from("<H", header, 16)[0]
                flags = struct.unpack_from("<I", header, 48)[0]
                # RV64 carries the compressed-instruction flag but uses LP64
                # (soft-float calling convention). The other targets use zero.
                if flags & ~(1 if arch == "riscv64" else 0):
                    raise ValueError(f"boot ELF ABI flags differ from SDK: {name}")
                if kind not in (2, 3) or (ext == "SO" and kind != 3):
                    raise ValueError(f"unexpected boot ELF type: {name}")
                if notes:
                    if size > 16*1024*1024:
                        raise ValueError(f"oversized boot ELF: {name}")
                    payload = bytearray()
                    for sector in boot.chain(first):
                        if len(payload) >= size:
                            raise ValueError(f"oversized boot ELF chain: {name}")
                        payload.extend(FAT["read"](boot.file, sector))
                    if len(payload) < size:
                        raise ValueError(f"short boot ELF chain: {name}")
                    require_sdk_note(payload[:size], name)
                native[name] = kind

    directory(2, "")
    for name, kind in REQUIRED[arch].items():
        if native.get(name) != kind:
            raise ValueError(f"missing required runtime: {name}")
    return native


def identity(target, disk, files, revision, schema):
    arch = "aarch64" if target == "pi5" else target
    is_ab = target == "pi5"
    layout = (((11, 12, 0xef), (0xda,), (11, 12), (11, 12)) if is_ab else
              ((11, 12, 0xef), (0xda,), (0,), (0,)))
    kernels, inventory, provenance = {}, {}, None
    with disk.open("rb") as stream:
        slots = FAT["image_partitions"](stream, layout)
        header = FAT["read"](stream, slots[1][1])
        if header[:8] != b"OUROSFV7":
            raise ValueError("release disk must contain OurFS v7")
        features = struct.unpack_from("<Q", header, 64)[0]
        if features not in (3, 7, 11, 15):
            raise ValueError("unexpected release filesystem features")
        for slot in (0, 3) if is_ab else (0,):
            boot = FAT["Fat"](stream, *slots[slot][1:])
            if schema >= 2:
                inventory[str(slot+1)] = native_inventory(boot, arch, notes=schema >= 3)
            if schema >= 3:
                record = json.loads(boot.contents(BUILD_RECORD, limit=32768))
                if (record["target"] != target or record["source"]["revision"] != revision or
                        record["sdk"]["architecture"] != arch or record["sdk"]["version"] != SDK_VERSION or
                        record["sdk"]["syscall_abi"] != SYSCALL_ABI or
                        not HEX.fullmatch(record["sdk"]["projection_sha256"]) or
                        not record["profile"] or not record["toolchain"]):
                    raise ValueError("invalid build provenance")
                if provenance is not None and record != provenance:
                    raise ValueError("Pi boot slots carry different build provenance")
                provenance = record
            if elf_machine(boot.contents(b"SHELL   ELF", limit=4*1024*1024)) != MACHINES[arch]:
                raise ValueError(f"boot shell architecture differs from {arch}")
            if is_ab:
                image = boot.contents(b"OUROS   IMG", limit=16*1024*1024)
                if image[56:60] != b"ARM\x64" or not stamp_matches(image, revision):
                    raise ValueError("Pi kernel header or source stamp mismatch")
                kernels[str(slot+1)] = hashlib.sha256(image).hexdigest()
        if is_ab and kernels["1"] != kernels["4"]:
            raise ValueError("Pi kernel differs between factory slots")
    if not is_ab:
        elf = files["kernel.elf"].read_bytes()
        if elf_machine(elf) != MACHINES[arch]:
            raise ValueError(f"kernel ELF architecture differs from {arch}")
        if target == "aarch64":
            flat = files["kernel.bin"].read_bytes()
            if flat[56:60] != b"ARM\x64" or not stamp_matches(flat, revision):
                raise ValueError("QEMU kernel header or source stamp mismatch")
    details = {"architecture": arch, "filesystem": {"format": "OurFS v7", "features": features},
               "boot_kernels": kernels}
    if schema >= 2:
        details.update(sdk_version=SDK_VERSION if schema >= 3 else 1, native_boot=inventory)
    if schema >= 3:
        details["provenance"] = provenance
    return details


def sdk_projection(hashes, arch):
    members = {name: digest for name, digest in hashes.items()
               if not name.startswith("targets/") or name.startswith(f"targets/{arch}/")}
    return hashlib.sha256(json.dumps(members, sort_keys=True).encode("ascii")).hexdigest()


def stamp_matches(image, revision):
    stamp = re.search(rb"Build commit=([a-f0-9]{7,40})(?:-dirty)?\n", image)
    return stamp is not None and revision.startswith(stamp[1].decode("ascii"))


def inspect(archive, target, revision, scratch, expected=None):
    before = {"name": archive.name, "sha256": sha(archive)}
    if expected and expected.get("archive") != before:
        raise ValueError("ZIP SHA-256 or name mismatch")
    with ZipFile(archive) as zipped:
        names = zipped.namelist()
        if len(names) != len({name.casefold() for name in names}) or not all(safe_filename(name) for name in names):
            raise ValueError("duplicate or unsafe ZIP member")
        if target == "pi5":
            disks = [name for name in names if name.endswith(".img")]
            if len(disks) != 1 or len(names) != 1:
                raise ValueError("expected one Pi 5 disk image")
        else:
            flat = {"aarch64": "kernel.bin", "riscv64": "OurOS-QEMU-RV64.img",
                    "x86_64": "OurOS-QEMU-x86_64.img"}[target]
            disks = [name for name in names if name.endswith("-root.img")]
            if len(disks) != 1 or set(names) != {disks[0], flat, "kernel.elf"}:
                raise ValueError("expected one QEMU root image and the two kernel payloads")
        members = {}
        files = {}
        for info in zipped.infolist():
            if info.is_dir() or not 0 < info.file_size <= 1024**3:
                raise ValueError("invalid release payload size")
            name = info.filename
            files[name] = scratch / name
            with zipped.open(info) as src, files[name].open("xb") as dst:
                shutil.copyfileobj(src, dst)
            members[name] = {"bytes": info.file_size, "sha256": sha(files[name])}
        if expected and expected.get("payloads") != members:
            raise ValueError("ZIP member SHA-256 or size mismatch")
    if sha(archive) != before["sha256"]:
        raise ValueError("ZIP changed during verification")
    schema = expected["schema"] if expected else 3
    if type(schema) is not int or schema not in (1, 2, 3):
        raise ValueError("unsupported release manifest schema")
    return {"schema": schema, "target": target, "archive": before, "disk": disks[0],
            "payloads": members, **identity(target, files[disks[0]], files, revision, schema)}


def create(archive, manifest, target, source):
    with tempfile.TemporaryDirectory(dir=manifest.parent) as tmp:
        record = inspect(archive, target, source["revision"], Path(tmp))
    record["source"] = source
    if record["provenance"]["source"] != source:
        raise ValueError("image build inputs differ from manifest source")
    with manifest.open("x", encoding="utf-8", newline="\n") as dest:
        json.dump(record, dest, indent=2, sort_keys=True)
        dest.write("\n")
    return record


def verify(archive, manifest, target, scratch, expected_source=None):
    record = json.loads(manifest.read_text(encoding="utf-8"))
    source = record["source"]
    commit = source["revision"]
    if (record["target"] != target or not re.fullmatch(r"[0-9a-f]{40}", commit) or
            not HEX.fullmatch(source["inputs_sha256"]) or
            not isinstance(source["working_tree_modified"], bool)):
        raise ValueError("invalid target or source snapshot")
    if expected_source is not None and source != expected_source:
        raise ValueError("source snapshot mismatch")
    observed = inspect(archive, target, commit, scratch, record)
    if observed["schema"] >= 3 and observed["provenance"]["source"] != source:
        raise ValueError("image build inputs differ from manifest source")
    if record != {**observed, "source": source}:
        raise ValueError("release metadata differs from inspected payloads")
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("create", "verify"))
    parser.add_argument("target", choices=TARGETS)
    parser.add_argument("zip", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--check-source", action="store_true")
    args = parser.parse_args()
    try:
        if args.operation == "create":
            record = create(args.zip, args.manifest, args.target, source_snapshot())
        else:
            with tempfile.TemporaryDirectory() as tmp:
                record = verify(args.zip, args.manifest, args.target, Path(tmp),
                                source_snapshot() if args.check_source else None)
    except (OSError, ValueError, KeyError, TypeError, BadZipFile) as error:
        parser.exit(1, f"Release manifest: {error}\n")
    print(f"PASS: {record['target']} release ZIP, payload hashes and metadata ({record['source']['revision']}).")


if __name__ == "__main__":
    main()
