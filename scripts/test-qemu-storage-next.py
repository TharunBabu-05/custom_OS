"""Run encrypted storage, overlays, watches, locks, and reflinks on disposable disks."""

import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
session = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))["session"]
PASSWORD = b"qemu-test-crypt"


def disk_devices(image):
    return ["-device", "qemu-xhci,id=xhci,p3=0",
            "-drive", f"file={image},if=none,format=raw,id=fixture",
            "-device", "usb-storage,bus=xhci.0,drive=fixture"]


def seal(source, destination):
    script = """
        import { sealImage } from './scripts/crypt-image.mjs';
        import { readFileSync } from 'node:fs';
        const password = readFileSync(0);
        try { sealImage(process.argv[1], process.argv[2], password); }
        finally { password.fill(0); }
    """
    subprocess.run(["node", "--input-type=module", "-e", script, source, destination],
                   input=PASSWORD, cwd=ROOT, check=True)


def sector(image, index, count=1):
    with image.open("rb") as disk:
        disk.seek(index * 512)
        return disk.read(count * 512)


def unlock(guest, password, result):
    guest.check("datainit", "OurFS-Crypt password (input hidden)")
    guest.check(password.decode("ascii"), result, timeout=40)


def shell(guest):
    guest.check("irqinit", "GICv2 initialization")
    guest.check("timerstart", "Periodic physical timer started")
    guest.check("appshell", "OurOS EL0 shell")


def run_app(guest, mode, marker):
    guest.check(f"run /boot/FSCHK.ELF {mode}", marker, timeout=20)
    guest.wait("child exit=0")
    print(f"PASS: {mode}")


def encrypted_and_namespace(kernel, image, temp):
    disk = temp / "crypt.img"
    seal(image, disk)
    mbr = sector(image, 0)
    entry = next(mbr[i:i+16] for i in range(446, 510, 16) if mbr[i+4] == 0xda)
    start = int.from_bytes(entry[8:12], "little")
    length = int.from_bytes(entry[12:16], "little")
    assert sector(disk, 0) == mbr and sector(disk, 1).startswith(b"OURCRYP1")
    assert not sector(disk, start).startswith(b"OUROSDAT")
    assert any(sector(disk, start + length - 1)), "Unused data sectors must also be ciphertext"
    assert sector(disk, 2048, 12) == sector(image, 2048, 12)
    with session(kernel, disk_devices(disk)) as guest:
        guest.check("storageinit", "/boot: FAT32")
        unlock(guest, b"incorrect-pass", "OurFS-Crypt unlock failed.")
        unlock(guest, PASSWORD, "OurFS-Crypt unlocked.")
        guest.check("overlaymount", "Writable boot overlay mounted at /overlay.")
        guest.check("overlaymount alpha", "Writable boot overlay mounted at /ovl-alpha.")
        guest.check("overlaymount beta", "Writable boot overlay mounted at /ovl-beta.")
        shell(guest)
        run_app(guest, "overlay", "PASS: overlay copy-up")
        run_app(guest, "watch", "PASS: VFS watch events")
        run_app(guest, "lock", "PASS: inherited descriptors")
        guest.check("run /boot/POSIXCHK.ELF", "PASS: POSIX flock and fcntl advisory locking.")
        guest.wait("child exit=0")
        guest.check("echo alpha-root > /ovl-alpha/tenant.txt", "child exit=0")
        guest.check("echo beta-root > /ovl-beta/tenant.txt", "child exit=0")
        guest.check("contain /ovl-alpha /CAT.ELF /tenant.txt", "alpha-root")
        guest.wait("child exit=0")
        guest.check("contain /ovl-beta /CAT.ELF /tenant.txt", "beta-root")
        guest.wait("child exit=0")
        guest.check("exit", "App resources restored")
        guest.send("write /data/crypt-check ciphertext-marker")
        guest.check("cat /data/crypt-check", "ciphertext-marker")
        guest.send("poweroff")
        assert guest.process.wait(timeout=15) == 0
    assert b"ciphertext-marker" not in sector(disk, start, length)
    with session(kernel, disk_devices(disk)) as guest:
        guest.check("storageinit", "/boot: FAT32")
        unlock(guest, PASSWORD, "OurFS-Crypt unlocked.")
        guest.check("cat /data/crypt-check", "ciphertext-marker")
        guest.check("datacheck", "matches_mounted=yes")
        guest.check("storagetest", "PASS: read-only storage")
    print("PASS: encrypted remount, and separate writable overlays used as container roots.")


def reflink(kernel, image, temp, encrypted):
    disk = temp / "reflink.img"
    if encrypted:
        seal(image, disk)
    else:
        qemu_img = ROOT / ".dist/qemu/qemu-img.exe"
        subprocess.run([qemu_img, "convert", "-f", "raw", "-O", "raw", "-S", "4096", image, disk],
                       check=True)
    with session(kernel, disk_devices(disk)) as guest:
        guest.check("storageinit", "/boot: FAT32")
        if encrypted:
            unlock(guest, PASSWORD, "OurFS-Crypt unlocked.")
            guest.wait("extents v6")
        else:
            guest.check("datainit", "extents v6")
        guest.check("datawrite on", "extents v6 writable")
        shell(guest)
        run_app(guest, "reflink", "PASS: reflink created a distinct inode")
        guest.check("exit", "App resources restored")
        guest.send("poweroff")
        assert guest.process.wait(timeout=15) == 0
    with session(kernel, disk_devices(disk)) as guest:
        guest.check("storageinit", "/boot: FAT32")
        if encrypted:
            unlock(guest, PASSWORD, "OurFS-Crypt unlocked.")
            guest.wait("extents v6")
        else:
            guest.check("datainit", "extents v6")
        shell(guest)
        run_app(guest, "reflink-reopen", "PASS: independent clone data")
    if encrypted:
        print("PASS: v6 reflink, copy-on-write and remount through AES-XTS")
        return
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                    ROOT / "scripts/data-v6-extents.ps1", "-Image", disk, "-Disk"],
                   cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    print("PASS: independent host reader accepted retained shared-extent checkpoints")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--v5", type=Path)
    parser.add_argument("--v6", type=Path)
    parser.add_argument("--encrypted-v6", action="store_true")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.elf")
    options = parser.parse_args()
    if not (options.v5 or options.v6):
        parser.error("Provide --v5 and/or --v6 boot image fixtures")
    if options.encrypted_v6 and not options.v6:
        parser.error("--encrypted-v6 requires --v6")
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        temp = Path(directory)
        if options.v5:
            encrypted_and_namespace(options.kernel.resolve(), options.v5.resolve(), temp)
        if options.v6:
            reflink(options.kernel.resolve(), options.v6.resolve(), temp, options.encrypted_v6)
