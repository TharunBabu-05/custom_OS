"""Plan, install or verify a signed OurOS factory release on a selected disk."""
import argparse
from contextlib import contextmanager, ExitStack
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
from zipfile import BadZipFile

ROOT = Path(__file__).resolve().parents[1]
RECOVERY = runpy.run_path(str(ROOT / "scripts/recover-pi5.py"))
MANIFEST = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))
REPOSITORY = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
CHUNK = 1024 * 1024
PROFILES = {"pi5": "pi5-ab", "x86_64": "x86-uefi", "aarch64": "qemu-arm", "riscv64": "qemu-sbi"}
REGULAR_LAYOUT = ((11, 12, 0xef), (0xda,), (0,), (0,))


def targets(fixtures):
    if fixtures:
        return [dict(row, bus="fixture", offline=True, readonly=False, sector=512)
                for row in RECOVERY["target_inventory"](fixtures)]
    if os.name != "nt":
        raise ValueError("Windows disk inventory or disposable --fixture files required")
    command = ("ConvertTo-Json -InputObject @(Get-Disk -ErrorAction Stop | Select-Object "
               "Number,UniqueId,Size,BusType,IsBoot,IsSystem,IsOffline,IsReadOnly,LogicalSectorSize) -Compress")
    raw = subprocess.check_output(["powershell", "-NoProfile", "-Command", command], text=True)
    return [{"id": row["UniqueId"].strip(), "path": Path(r"\\.\PhysicalDrive" + str(row["Number"])),
             "bytes": row["Size"], "system": row["IsBoot"] or row["IsSystem"],
             "bus": row["BusType"], "offline": row["IsOffline"], "readonly": row["IsReadOnly"],
             "sector": row["LogicalSectorSize"]} for row in json.loads(raw)
            if row.get("UniqueId") and row["UniqueId"].strip()]


def choose(rows, identity, size):
    matches = [row for row in rows if row["id"] == identity]
    if not identity or len(matches) != 1:
        raise ValueError("select exactly one target by its stable ID")
    row = matches[0]
    # Get-Disk BusType serializes as its numeric Storage enum on Windows.
    if (row["system"] or row["bus"] not in ("USB", "SD", "MMC", "NVMe", "fixture", 7, 12, 13, 17) or
            row["sector"] != 512 or row["bytes"] < size or row["bytes"] % 512):
        raise ValueError("target is a system disk, unsupported transport/geometry, or too small")
    return row


@contextmanager
def target_stream(row, writing):
    if row["bus"] == "fixture":
        with row["path"].open("r+b" if writing else "rb") as stream:
            info = os.fstat(stream.fileno())
            if (info.st_dev, info.st_ino, info.st_size) != (*row["file_key"], row["bytes"]):
                raise ValueError("fixture identity changed")
            yield stream
        return
    # An exclusive Windows device handle prevents other opens during installation.
    import ctypes
    from ctypes import wintypes
    import msvcrt
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = create(str(row["path"]), 0xc0000000 if writing else 0x80000000, 0, None, 3, 0, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        descriptor = msvcrt.open_osfhandle(handle, os.O_BINARY | (os.O_RDWR if writing else os.O_RDONLY))
    except OSError:
        kernel.CloseHandle(handle)
        raise
    with os.fdopen(descriptor, "r+b" if writing else "rb", buffering=0) as stream:
        yield stream


def hash_prefix(stream, length):
    if length<=0:
        raise ValueError("invalid image length")
    stream.seek(0)
    digest = hashlib.sha256()
    while length:
        data = stream.read(min(length, CHUNK))
        if not data:
            raise ValueError("short target readback")
        digest.update(data)
        length -= len(data)
    return digest.hexdigest()


def verify_signature(manifest, signature, key):
    openssl = REPOSITORY["default_openssl"]()
    subprocess.run([openssl, "dgst", "-sha256", "-verify", key, "-signature", signature, manifest],
                   check=True, capture_output=True)


def release_layout(image, profile):
    if profile == "pi5":
        return RECOVERY["inventory"](image)
    with image.open("rb") as disk:
        rows = RECOVERY["AB"]["image_partitions"](disk, REGULAR_LAYOUT)
    if profile == "x86_64" and rows[0][0] != 0xef:
        raise ValueError("x86 UEFI installation requires an EFI system partition")
    return {"partitions": [{"partition": i, "type": kind, "first_lba": first, "sectors": size}
                           for i, (kind, first, size) in enumerate(rows, 1) if kind],
            "boot_partition": 1, "data_partition": 2}


def authenticated_release(archive, manifest, signature, key, profile, work):
    signed = work / "release.manifest.json"
    signed.write_bytes(manifest.read_bytes())
    verify_signature(signed, signature, key)
    release = MANIFEST["verify"](archive, signed, profile, work)
    return release, work / release["disk"], MANIFEST["sha"](signed)


def install(archive, manifest, signature, key, fixtures, identity, confirmation, compiler,
            *, apply=False, readback=None, profile="pi5", verify=False):
    # Verify and extract the authenticated archive before selecting any write target.
    with tempfile.TemporaryDirectory() as raw:
        work = Path(raw)
        if profile not in PROFILES or (apply and verify):
            raise ValueError("unsupported installation profile or mode")
        release, image, manifest_sha = authenticated_release(archive, manifest, signature, key, profile, work)
        if profile == "pi5":
            RECOVERY["AB"]["verify_acceptance"](image)
        runpy.run_path(str(ROOT / "scripts/backup-v7.py"))["verify_image"](image, compiler)
        expected = release["payloads"][release["disk"]]["sha256"]
        size = image.stat().st_size
        layout = release_layout(image, profile)
        rows = targets(fixtures)
        selected = choose(rows, identity, size)
        if selected["bus"] == "fixture" and sum(row["file_key"] == selected["file_key"] for row in rows) != 1:
            raise ValueError("target fixture is listed through more than one path")
        if selected["bus"] == "fixture" and any(os.path.samefile(selected["path"], p)
                for p in (archive, manifest, signature, key)):
            raise ValueError("target overlaps an input artifact")
        report = {"target_id": identity, "target_bytes": selected["bytes"], "transport": selected["bus"],
                  "profile": PROFILES[profile],
                  "image_bytes": size, "image_sha256": expected, "source": release["source"],
                  "manifest_sha256": manifest_sha, "layout": layout,
                  "impact": "All existing partitions and data on the selected disk will be inaccessible after install.",
                  "overwritten_bytes": size, "tail_bytes_untouched": selected["bytes"] - size,
                  "status": "PREVIEW", "created_at": datetime.now(timezone.utc).isoformat()}
        if verify:
            with target_stream(selected, False) as target:
                if hash_prefix(target, size) != expected:
                    raise ValueError("installed bytes differ from the signed factory image")
            report["status"] = "SIGNED FACTORY IMAGE VERIFIED"
            return report
        if not apply:
            return report
        if confirmation != identity or not selected["offline"] or selected["readonly"]:
            raise ValueError("apply requires the exact confirmed ID and an offline writable disk")
        if readback and readback.exists():
            raise ValueError("readback destination already exists")
        if choose(targets(fixtures), identity, size) != selected:
            raise ValueError("target identity changed after preview")
        with ExitStack() as stack:
            staged_capture = None
            if readback:
                temp = Path(stack.enter_context(tempfile.TemporaryDirectory(
                    prefix=".ouros-readback-", dir=readback.resolve().parent)))
                staged_capture = temp / "capture.img"
                capture = stack.enter_context(staged_capture.open("xb"))
            target = stack.enter_context(target_stream(selected, True))
            source = stack.enter_context(image.open("rb"))
            if choose(targets(fixtures), identity, size) != selected:
                raise ValueError("target identity changed before write")
            # Reject both GPT headers, including a damaged backup-only or
            # primary-only layout. Do not clear bytes beyond the signed image.
            for offset in (512, selected["bytes"] - 512):
                target.seek(offset)
                sector = target.read(512)
                if len(sector) != 512:
                    raise ValueError("unable to inspect target GPT headers")
                if sector[:8] == b"EFI PART":
                    raise ValueError("existing GPT header; clear the dedicated disk separately")
            target.seek(0)
            while block := source.read(CHUNK):
                if target.write(block) != len(block):
                    raise OSError("short disk write")
            target.flush()
            os.fsync(target.fileno())
            if hash_prefix(target, size) != expected:
                raise ValueError("exact readback differs from signed image")
            if staged_capture is not None:
                target.seek(0)
                remaining = size
                while remaining:
                    block = target.read(min(CHUNK, remaining))
                    if not block:
                        raise ValueError("short readback capture")
                    if capture.write(block) != len(block):
                        raise OSError("short capture write")
                    remaining -= len(block)
                capture.flush()
                os.fsync(capture.fileno())
                capture.close()
                if MANIFEST["sha"](staged_capture) != expected:
                    raise ValueError("saved capture differs from signed image")
                RECOVERY["publish"](staged_capture, readback)
        report["status"] = "READBACK VERIFIED"
        report["physical_boot"] = "PENDING"
        return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("list", "preview", "apply", "verify"))
    parser.add_argument("--profile", choices=PROFILES, default="pi5")
    for name in ("archive", "manifest", "signature", "public-key", "host-compiler", "readback"):
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--fixture", action="append", type=Path, default=[])
    parser.add_argument("--target-id")
    parser.add_argument("--confirm-id")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    try:
        if args.report and args.report.exists():
            raise ValueError("report destination already exists")
        if args.mode == "list":
            rows = targets(args.fixture)
            result = [{k: str(v) if isinstance(v, Path) else v for k, v in row.items() if k != "file_key"}
                      for row in rows]
        else:
            if not all((args.archive, args.manifest, args.signature, args.public_key, args.host_compiler)):
                parser.error("archive, manifest, detached signature, trusted public key and host compiler are required")
            result = install(args.archive, args.manifest, args.signature, args.public_key, args.fixture,
                             args.target_id, args.confirm_id, args.host_compiler,
                             apply=args.mode == "apply", readback=args.readback, profile=args.profile,
                             verify=args.mode == "verify")
        if args.report:
            with args.report.open("x", encoding="utf-8") as stream:
                json.dump(result, stream, indent=2)
                stream.write("\n")
        print(json.dumps(result, indent=2))
    except (ValueError, OSError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"OurOS installer: {error}\n")


if __name__ == "__main__":
    main()
