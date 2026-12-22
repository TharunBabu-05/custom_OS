"""Build a bootable Pi Zero 2 W SD image from the AArch64 kernel and pinned firmware."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
from urllib.request import urlopen


ROOT = Path(__file__).resolve().parents[1]
REVISION = "ab5c7f86283ceb58b7adb269cae1d16092a31bf6"
URL = f"https://raw.githubusercontent.com/raspberrypi/firmware/{REVISION}/boot/"
ASSETS = {
    "BOOTCODE.BIN": ("bootcode.bin", "beb5da60b58f6ef334a92801cbf033c08314fae081761e2fdc904d1a7ef457cc"),
    "START.ELF": ("start.elf", "b6d71274c1c8a2bd5f1cfe06f1d0f91a34d72c8327befc3c2b6ea1f0f7b55962"),
    "FIXUP.DAT": ("fixup.dat", "54de0b50e1f1634b872a88836456a845abdfef21504daf23f83437301a679f56"),
    "Z2W.DTB": ("bcm2710-rpi-zero-2-w.dtb", "5b31bc70011e454f482ba323b1eca22bf54fa2fa4682576ee73816a2eccfa277"),
    "BRCMLIC.TXT": ("LICENCE.broadcom", "c7283ff51f863d93a275c66e3b4cb08021a5dd4d8c1e7acc47d872fbe52d3d6b"),
    "COPYING.LNX": ("COPYING.linux", "af8067302947c01fd9eee72befa54c7e3ef8a48fecde7fd71277f2290b2bf0f7"),
}


def sha256(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def asset(cache, name, expected):
    path = cache / name
    if not path.is_file():
        if os.environ.get("OUROS_OFFLINE") == "1":
            raise ValueError(f"Offline firmware dependency missing: {path}")
        with urlopen(URL + name, timeout=30) as response:
            data = response.read(4 * 1024 * 1024)
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"Firmware download digest differs for {name}")
        path.write_bytes(data)
    if sha256(path) != expected:
        raise ValueError(f"Cached firmware digest differs for {name}")
    return path


def add_data_partition(source, destination):
    """Extend the generated 64 MiB boot disk to 128 MiB with OurFS v7."""
    with source.open("r+b") as disk:
        mbr = bytearray(disk.read(512))
        if source.stat().st_size != 64 * 1024 * 1024 or len(mbr) != 512 or mbr[510:] != b"\x55\xaa" or any(mbr[462:510]):
            raise ValueError("Expected a single-partition 64 MiB boot image")
        start = source.stat().st_size // 512
        first, length = struct.unpack_from("<II", mbr, 454)
        if first + length != start:
            raise ValueError("Boot partition must end at the original image boundary")
        mbr[466] = 0xDA
        struct.pack_into("<II", mbr, 470, start, start)
        disk.seek(0)
        disk.write(mbr)
        disk.truncate(start * 1024)
    runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"](source, destination, 32, path_cow=True)


def build(kernel, apps, archive, cache):
    with kernel.open("rb") as file:
        header = file.read(64)
    if header[56:60] != b"ARM\x64" or int.from_bytes(header[8:16], "little") != 0x80000:
        raise ValueError("Expected the Zero 2 W AArch64 boot image")
    cache.mkdir(parents=True, exist_ok=True)
    archive.parent.mkdir(parents=True, exist_ok=True)
    disk_tools = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))
    fat_tools = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
    with tempfile.TemporaryDirectory(dir=archive.parent) as work:
        stage = Path(work)
        sources = {name: asset(cache, original, digest) for name, (original, digest) in ASSETS.items()}
        sources.update({name: apps / name for name in ("SHELL.ELF", "HELLO.ELF")})
        sources.update({"CONFIG.TXT": ROOT / "boot/rpi_zero2w/config.txt", "KERNEL8.IMG": kernel,
                        "OUROSLIC.TXT": ROOT / "LICENSE"})
        for name, source in sources.items():
            shutil.copyfile(source, stage / name)
        (stage / "CMDLINE.TXT").write_bytes(b"ouros.startup=monitor\n")
        files = sorted(stage.iterdir())
        image = stage / archive.with_suffix(".img").name
        boot_image = stage / "boot-only.img"
        disk_tools["write_disk"](boot_image, None, files, label=b"OUROSZERO2W", boot_sectors=129024)
        add_data_partition(boot_image, image)
        with image.open("rb") as disk:
            fat = fat_tools["Fat"](disk, disk_tools["START"], 129024)
            for path in files:
                stem, suffix = path.name.split(".")
                name = f"{stem:8s}{suffix:3s}".encode("ascii")
                if hashlib.sha256(fat.contents(name)).hexdigest() != sha256(path):
                    raise ValueError(f"Boot image readback differs for {path.name}")
        manifest = stage / archive.with_suffix(".manifest.json").name
        manifest.write_text(json.dumps({"board": "rpi_zero2w", "firmware_revision": REVISION,
                                        "image": image.name, "sha256": sha256(image),
                                        "kernel_sha256": sha256(kernel), "data_format": "OurFS v7",
                                        "data_bytes": 64 * 1024 * 1024}, indent=2) + "\n", encoding="utf-8")
        disk_tools["archive_image"](archive, [image, manifest])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/rpi_zero2w/kernel.bin")
    parser.add_argument("--apps", type=Path, default=ROOT / "build/apps")
    parser.add_argument("--cache", type=Path, default=ROOT / "build/zero2w-firmware")
    args = parser.parse_args()
    if args.archive.suffix.lower() != ".zip":
        parser.error("Use a .zip output path")
    try:
        build(args.kernel, args.apps, args.archive, args.cache)
    except (OSError, ValueError) as error:
        parser.exit(1, f"Pi Zero 2 W image: {error}\n")
