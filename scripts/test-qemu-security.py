"""Verify the security ABI, durable audit log and signed execution in local QEMU."""
import argparse
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
KERNEL = BUILD / "handoff-test/kernel.elf"
PLATFORM = runpy.run_path(str(ROOT / "scripts/test-qemu-memory.py"))
SIGNER = runpy.run_path(str(ROOT / "scripts/sign-elf.py"))
session, timer = PLATFORM["session"], PLATFORM["timer"]


def power(script, *arguments, capture=False):
    return subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                           ROOT / "scripts" / script, *arguments], cwd=ROOT, check=True, text=True,
                          stdout=subprocess.PIPE if capture else None)


def devices(image, net=False):
    args = ["-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
            "-drive", f"file={image},if=none,format=raw,id=media",
            "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"]
    if net:
        args.extend(("-netdev", "user,id=lan,restrict=on", "-device", "virtio-net-device,netdev=lan"))
    return args


def boot_media(guest, data=True):
    timer(guest)
    guest.check("storageinit", "/boot: FAT32")
    if data:
        guest.check("datainit", "/data: OurOS extents v5")


def app(guest, args, marker=None, seconds=35):
    guest.send(f"appterm {seconds} /boot/{args}")
    if marker:
        guest.wait(marker, seconds + 5)
    result = guest.wait("process=0 path=", seconds + 5)
    guest.wait("App resources restored")
    return result


def test_audit(guest):
    guest.check("appshell", "OurOS EL0 shell")
    started = time.monotonic()
    guest.check("run /boot/SECCHK.ELF audit", "PASS: security audit.", timeout=25)
    guest.wait("child exit=0")
    print(f"PASS: security audit within the default shell budget ({time.monotonic()-started:.2f} s including input).")
    guest.check("exit", "App resources restored")
    guest.check("qnet up", "virtio-net DHCP started")
    # DHCP selection and duplicate-address probing run in separate bounded
    # guest windows. Allow both to finish on slower hosted TCG runners.
    deadline = time.monotonic() + 65
    while time.monotonic() < deadline:
        state = guest.check("qnet", " address=")
        if "virtio-net ready address=10.0.2.15 gateway=0.0.0.0" in state:
            break
        time.sleep(.2)
    else:
        raise RuntimeError(f"QEMU restricted LAN did not publish its lease: {state}")
    guest.check("qnet route 10.0.2.2", "IPv4 route interface=primary source=10.0.2.15 next_hop=10.0.2.2")
    guest.check("qnet route 192.0.2.1", "IPv4 route unavailable.")
    assert "code=0 " in app(guest, "FW.ELF add out drop udp4 any 10.0.2.2/32 0,4040,new")
    assert "code=1 " in app(guest, "UDPCHK.ELF 10.0.2.2 4040 audit", seconds=25)
    flushed = app(guest, "AUDITD.ELF flush")
    assert "code=0 " in flushed, "\n".join(guest.recent)
    guest.send("appterm 15 /boot/AUDITD.ELF dump")
    status = guest.wait("Audit records=")
    count = re.search(r"records=(\d+) pending=0 lost=0 state=1", status)
    assert count and int(count[1]) >= 4, status
    tip = guest.wait("tip ").split()[-1]
    for i in range(1, int(count[1])+1):
        guest.wait(f"{i} ", 10)
    guest.wait("App resources restored")
    output = "\n".join(guest.recent)
    for kind in ("login", "syscall-filter", "capability", "firewall"):
        assert f" {kind} uid=" in output, output
    assert len(tip) == 64
    guest.check("qnet down", "virtio-net stopped")
    return tip


def baseline(image):
    with tempfile.TemporaryDirectory(dir=BUILD) as folder:
        disk = Path(folder) / "audit.img"
        shutil.copyfile(image, disk)
        with session(KERNEL, devices(disk, net=True), cpu="max") as guest:
            boot_media(guest)
            assert "code=0 " in app(guest, "SECCHK.ELF keyring", "PASS: security keyring.")
            assert "code=0 " in app(guest, "SECCHK.ELF ce", "PASS: security ce.")
            assert "code=0 " in app(guest, "SECCHK.ELF attest", "PASS: security attest.")
            assert "code=0 " in app(guest, "SECCHK.ELF keyring", "PASS: security keyring.")
            print("PASS: ARM crypto vectors, measured-boot replay and keyring lifecycle.")
            tip = test_audit(guest)
            guest.check("poweroff", "Poweroff: storage synchronized")
        with session(KERNEL, devices(disk), cpu="max") as guest:
            boot_media(guest)
            assert "code=0 " in app(guest, f"AUDITD.ELF verify {tip}", "PASS: audit chain")
            assert "code=1 " in app(guest, f"AUDITD.ELF verify {'00' * 32}", "FAIL: audit chain")
    print("PASS: crypto vectors, replayed measurements, key permissions and persistent audit checkpoint.")


def tamper_library(image):
    # Change only file data on this disposable FAT copy. Preserve FAT and layout
    # so that the loader reaches signature verification, rather than an I/O error.
    with image.open("r+b") as stream:
        def read(address, size):
            stream.seek(address)
            return stream.read(size)

        start = struct.unpack("<I", read(454, 4))[0] * 512
        boot = read(start, 512)
        size, stride, reserved, fats = struct.unpack_from("<HBHB", boot, 11)
        sectors = struct.unpack_from("<I", boot, 36)[0]
        fat = start + size * reserved
        data = fat + size * sectors * fats
        cluster_size = size * stride
        def lookup(cluster, name):
            visited = set()
            while 2 <= cluster < 0x0ffffff8 and cluster not in visited:
                visited.add(cluster)
                contents = read(data + (cluster - 2) * cluster_size, cluster_size)
                for at in range(0, cluster_size, 32):
                    row = contents[at:at+32]
                    if row[:11] == name:
                        return struct.unpack_from("<H", row, 20)[0] << 16 | struct.unpack_from("<H", row, 26)[0]
                cluster = struct.unpack("<I", read(fat + 4 * cluster, 4))[0] & 0x0fffffff
            return None

        root = struct.unpack_from("<I", boot, 44)[0]
        folder = lookup(root, b"LIB        ")
        first = lookup(folder if folder is not None else root, b"LIBC    SO ")
        if first is None:
            raise RuntimeError("Signed fixture has no LIBC.SO")
        offset = data + (first - 2) * cluster_size + 100
        value = read(offset, 1)[0]
        stream.seek(offset)
        stream.write(bytes((value ^ 1,)))


def signed_prepare(path):
    openssl = SIGNER["find_openssl"]()
    key, wrong = path / "trusted.pem", path / "other.pem"
    for dest in (key, wrong):
        subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt",
                        "ec_paramgen_curve:P-256", "-out", dest], check=True, capture_output=True)
    pinned = path / "pinned.bin"
    pinned.write_bytes(SIGNER["public_key"](openssl, key))
    hello = BUILD / "apps/HELLO.ELF"
    unsigned, modified, untrusted = (path / f"QTEST{name}.BIN" for name in ("UNS", "MOD", "KEY"))
    shutil.copyfile(hello, unsigned)
    SIGNER["sign"](openssl, key, hello, modified)
    edited = bytearray(modified.read_bytes())
    edited[128] ^= 1
    modified.write_bytes(edited)
    SIGNER["sign"](openssl, wrong, hello, untrusted)
    command = ("& scripts/image-rpi5.ps1 -Console header -DataVersion 5 -KeepBuildFiles -BuildOnly "
               f"-ExecSigningKey '{key.as_posix()}' -TestBootFile @('{unsigned.as_posix()}',"
               f"'{modified.as_posix()}','{untrusted.as_posix()}')")
    output = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
                             command], text=True, stdout=subprocess.PIPE, cwd=ROOT, check=True).stdout
    fixture = Path(next(line[7:] for line in output.splitlines() if line.startswith("IMAGE: ")))
    disk = path / "signed.img"
    shutil.copyfile(fixture, disk)
    if fixture.name == "disk.img" and fixture.parent.name.startswith("disk-stage-") and fixture.parent.parent == BUILD / "rpi5-header":
        fixture.unlink()
    return disk, pinned


def signed():
    with tempfile.TemporaryDirectory(dir=BUILD) as folder:
        disk,pinned=signed_prepare(Path(folder))
        config = "ouros.startup=monitor ouros.enforce_sig=1"
        try:
            power("build.ps1", "-Target", "handoff-test", "-KeepBuildFiles", "-ExecPublicKey", pinned)
            with session(KERNEL, devices(disk), boot=config, cpu="max") as guest:
                boot_media(guest)
                guest.check("attestinfo", "enforce_signatures=1 pinned_keys=1")
                assert "code=0 " in app(guest, "HELLO.ELF", "Hello from an OurOS EL0 application.")
                for name in ("UNS", "MOD", "KEY"):
                    guest.check(f"apprun /boot/QTEST{name}.BIN", "ELF signature refused.")
                assert "code=0 " in app(guest, "DYNCHK.ELF", "PASS:")
                assert "code=0 " in app(guest, "SECCHK.ELF attest", "PASS: security attest.")
            tamper_library(disk)
            with session(KERNEL, devices(disk), boot=config, cpu="max") as guest:
                boot_media(guest, data=False)
                guest.check("apprun /boot/DYNCHK.ELF", "ELF dependency signature refused: LIBC.SO")
            with session(KERNEL, devices(disk), boot=f"{config} ouros.enforce_sig=0", cpu="max") as guest:
                boot_media(guest, data=False)
                guest.check("attestinfo", "enforce_signatures=1")
                guest.check("apprun /boot/QTESTUNS.BIN", "ELF signature refused.")
        finally:
            power("build.ps1", "-Target", "handoff-test", "-KeepBuildFiles")
            power("build.ps1", "-Target", "rpi5", "-Console", "header", "-KeepBuildFiles")
    print("PASS: trusted execution and dynamic linking; rejected unsigned, edited and untrusted binaries.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, nargs="?")
    parser.add_argument("--signed", action="store_true")
    options = parser.parse_args()
    if options.image:
        baseline(options.image.resolve())
    if options.signed:
        signed()
    if not options.image and not options.signed:
        parser.error("Provide a v5 image, --signed, or both.")
