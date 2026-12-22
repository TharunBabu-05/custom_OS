"""Assemble a versioned, relocatable host SDK from the normal target builds."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import tempfile
from uuid import uuid4
from zipfile import ZipFile, ZipInfo, ZIP_DEFLATED

ROOT = Path(__file__).resolve().parents[1]
TARGETS = {
    "aarch64": ("build/apps", "user/runtime/user-segmented.ld",
                ("start.o", "libposix.a", "LIBC.SO", "LD-OUROS.SO", "start-dynamic.o", "user-dynamic.ld")),
    "riscv64": ("build/riscv64-virt", "user/runtime/user-riscv64.ld", ("libposix.a", "libuos.so", "start-riscv64.o")),
    "x86_64": ("build/x86_64-virt", "linker/x86_64-user.ld", ("libposix.a", "libuos.so", "start.o")),
}
PORTABLE_PIE = {"riscv64": "user/runtime/user-riscv64-pie.ld", "x86_64": "linker/x86_64-user-pie.ld"}
def populate(root, arches=TARGETS):
    headers = root / "include"
    shutil.copytree(ROOT / "user/runtime/posix", headers / "posix")
    shutil.copyfile(ROOT / "user/runtime/posix/inttypes.h", headers / "inttypes.h")
    for name in ("user_abi.h", "user_security.h", "app_args.h", "app_env.h", "sdk_version.h",
                 "sdk_caps.h", "package_format.h", "gui_client.h", "desktop_canvas.h", "ui.h",
                 "ecdsa.h", "p256.h", "sha256.h", "crypto.h"):
        shutil.copyfile(ROOT / "include" / name, headers / name)
    for name in ("user.h", "libc.h", "positioned_io.h", "uos_mutex.h"):
        shutil.copyfile(ROOT / "user/runtime" / name, headers / name)
    for name in ("string", "stdlib", "ctype"):
        (headers / "posix" / f"{name}.h").write_text('#include "libc.h"\n', encoding="ascii")
    for arch in arches:
        build, linker, extra = TARGETS[arch]
        target = root / "targets" / arch
        target.mkdir(parents=True)
        shutil.copyfile(ROOT / linker, target / "user.ld")
        if arch in PORTABLE_PIE:
            shutil.copyfile(ROOT / PORTABLE_PIE[arch], target / "user-dynamic.ld")
        for name in ("libuos.a", *extra):
            installed = "crt0.o" if name in ("start.o", "start-riscv64.o") else name
            shutil.copyfile(ROOT / build / name, target / installed)
    for name in ("build.py", "sample.c", "README.md", "meson.build"):
        shutil.copyfile(ROOT / "user/sdk" / name, root / name)
    for name in ("cmake", "examples/cmake"):
        shutil.copytree(ROOT / "user/sdk" / name, root / name)
    shutil.copyfile(ROOT / "user/sdk/capabilities.json", root / "capabilities.json")
    sources = root / "src"
    sources.mkdir()
    shutil.copyfile(ROOT / "user/sdk/pkgapply.c", sources / "pkgapply.c")
    for name in ("ecdsa.c", "p256.c", "sha256.c", "crypto.c"):
        shutil.copyfile(ROOT / "lib" / name, sources / name)
    shutil.copyfile(ROOT / "LICENSE", root / "LICENSE")
    hashes = {}
    for member in sorted(root.rglob("*")):
        if member.is_file():
            hashes[member.relative_to(root).as_posix()] = hashlib.sha256(member.read_bytes()).hexdigest()
    return hashes


def inventory(root):
    release = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))
    source = release["source_snapshot"]()
    hashes = populate(root)
    if source != release["source_snapshot"]():
        raise ValueError("SDK inputs changed while packaging")
    capabilities = json.loads((root / "capabilities.json").read_text(encoding="utf-8"))
    metadata = {"sdk_version": release["SDK_VERSION"], "syscall_abi": release["SYSCALL_ABI"],
                "syscall_abi_minor": capabilities["syscall_abi_minor"],
                "source_revision": source["revision"], "source": source,
                "targets": list(TARGETS), "sha256": hashes}
    (root / "sdk.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")


def build(destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
        root = Path(temporary)
        inventory(root)
        members = [member for member in sorted(root.rglob("*")) if member.is_file()]
        # A sibling file inherits the delivery directory's Windows ACL.
        candidate = destination.with_name(f".{destination.name}.{uuid4().hex}.part")
        stream = candidate.open("xb")
        try:
            with stream, ZipFile(stream, "w", ZIP_DEFLATED) as archive:
                for member in members:
                    entry = ZipInfo(member.relative_to(root).as_posix(), (2026, 1, 1, 0, 0, 0))
                    archive.writestr(entry, member.read_bytes(), ZIP_DEFLATED)
            with ZipFile(candidate) as archive:
                if archive.testzip() is not None:
                    raise ValueError("SDK ZIP validation failed")
                metadata = json.loads(archive.read("sdk.json"))
                for name, digest in metadata["sha256"].items():
                    if hashlib.sha256(archive.read(name)).hexdigest() != digest:
                        raise ValueError(f"SDK payload mismatch: {name}")
            candidate.replace(destination)
        finally:
            candidate.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build(args.output.resolve())
    print(f"Verified SDK archive {args.output}")
