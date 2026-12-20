"""Verify large v7 files, mmap writeback and cross-architecture disk interchange."""
import argparse
import hashlib
from pathlib import Path
import re
import runpy
import struct
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ARCH_TEST = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
WORKLOAD = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
SPACE = r"v7 blocks reserved=(\d+) allocated=(\d+) free=(\d+)"
SECTOR, BLOCK = 512, 4096


def read_at(disk, offset, size):
    disk.seek(offset)
    data = disk.read(size)
    if len(data) != size:
        raise ValueError("Short image read")
    return data


def read_file(image, name):
    """Independently read the small fixture's root inodes and checked extent tree."""
    with image.open("rb") as disk:
        base = struct.unpack("<I", read_at(disk, 470, 4))[0]*SECTOR
        magic, blocks, table, _, data, count, _, _, features = struct.unpack(
            "<8s8Q", read_at(disk, base, 72))
        if magic != b"OUROSFV7" or features not in (7, 15):
            raise ValueError("Wrong fixture format")
        inode = None
        for n in range(1, count):
            entry = read_at(disk, base+(table+n)*BLOCK, SECTOR)
            if entry[32:96].split(b"\0", 1)[0] == name.encode():
                inode = entry
                break
        if inode is None:
            raise ValueError(f"Missing {name}")
        kind, parent, size, root = struct.unpack_from("<4Q", inode)
        if kind != 1 or parent != 1 or size > 128*1024*1024:
            raise ValueError("Unexpected fixture inode")
        out = bytearray(size)

        def fetch(block, length):
            if not data <= block < blocks:
                raise ValueError("Extent outside allocation area")
            return read_at(disk, base+block*BLOCK, length)

        def walk(block, digest=None):
            node = fetch(block, SECTOR)
            if digest is not None and hashlib.sha256(node).digest() != digest:
                raise ValueError("Index child checksum mismatch")
            if node[:8] == b"OURIDX7\x80":
                children = struct.unpack_from("<Q", node, 16)[0]
                for i in range(children):
                    _, child, seal = struct.unpack_from("<QQ32s", node, 32+48*i)
                    walk(child, seal)
            else:
                next_block, rows = struct.unpack_from("<QQ", node)
                if next_block:
                    raise ValueError("Fixture should use indexed or single extents")
                for i in range(rows):
                    logical, physical, run, seal = struct.unpack_from("<QQQ32s", node, 16+56*i)
                    payload = fetch(physical, BLOCK)
                    if run != 1 or hashlib.sha256(payload).digest() != seal:
                        raise ValueError("Data checksum mismatch")
                    pos = logical*BLOCK
                    take = min(BLOCK, size-pos)
                    if take <= 0:
                        raise ValueError("Logical block beyond EOF")
                    out[pos:pos+take] = payload[:take]

        if root:
            walk(root)
        return bytes(out), struct.unpack_from("<3Q", inode, 96)


def boot_v7(disk, log, *, block_debug=None, smp=1, serial_socket=False):
    return WORKLOAD["Guest"](ROOT / ".dist/qemu/qemu-system-aarch64.exe",
                             ROOT / "build/handoff-test/kernel.bin", disk, 0, log,
                             block_debug=block_debug, smp=smp, serial_socket=serial_socket)


def shell_v7(guest):
    guest.boot(data_expected="/data: OurFS v7")
    guest.expect("appshell", "OurOS EL0 shell")


def cut_after(guest, command, marker, timeout=45):
    line = guest.expect(command, rf"^(?:{marker}|child exit=\d+)$", timeout).group()
    if line.startswith("child exit"):
        raise RuntimeError(f"Expected {marker}, got {line}. See {guest.log}")
    guest.process.kill()


def scale(source, compiler, logs, raw):
    disk = raw / "large.img"
    WORKLOAD["format_v7"](source, disk, 32, data_mib=32, path_cow=True)
    with boot_v7(disk, logs / "large-write.log") as guest:
        shell_v7(guest)
        guest.app("run -t 30 /boot/FSCHK.ELF v7-large", r"^PASS: v7 sparse 16 MiB file")
        guest.expect("exit", "App resources restored")
        live = guest.expect("datainfo", SPACE).groups()
        guest.poweroff()
    with boot_v7(disk, logs / "large-reopen.log") as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.expect("stat /data/large", r"16777216")
        guest.poweroff()
    checked = re.search(SPACE, WORKLOAD["fsck"](disk, compiler))
    if checked is None or checked.groups() != live:
        raise RuntimeError("Mounted and offline space totals differ")
    expected = bytearray(16*1024*1024)
    expected[:5] = b"start"
    expected[len(expected)//2+7:len(expected)//2+13] = b"middle"
    expected[-8] = ord("t")
    expected[-3:] = b"end"
    got, _ = read_file(disk, "large")
    if hashlib.sha256(expected).digest() != hashlib.sha256(got).digest():
        raise RuntimeError("16 MiB file hash mismatch")
    print("PASS: 16 MiB file survived reboot. Host hash and space accounting agree.")
    backup = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))
    archive, restored = raw / "sparse.zip", raw / "restored.img"
    backup["backup"](disk, archive, compiler)
    backup["restore"](archive, restored, compiler)
    if read_file(restored, "large") != read_file(disk, "large"):
        raise RuntimeError("Restored sparse payload or metadata differs")
    print("PASS: sparse v7 backup and restore preserve the reopened payload and inode metadata.")
    for case in ("fsync", "msync", "full"):
        disk = raw / f"{case}.img"
        WORKLOAD["format_v7"](source, disk, 32, path_cow=True)
        with boot_v7(disk, logs / f"map-{case}.log") as guest:
            shell_v7(guest)
            command = f"run -t 90 /boot/FSCHK.ELF v7-map-{case}"
            marker = "PASS: v7 fsync and msync report ENOSPC" if case == "full" else "PASS: v7 mapped update durable"
            cut_after(guest, command, marker, timeout=100)
        WORKLOAD["fsck"](disk, compiler)
        marker = b"buffer!" if case == "full" else b"durable"
        got, _ = read_file(disk, "mapped")
        if got != marker.ljust(BLOCK, b"\0"):
            raise RuntimeError(f"Unexpected durable bytes after {case}: {got[:8]!r}")
        print(f"PASS: {case} mapping coherence and persisted bytes")
    config = logs / "write-error.cfg"
    config.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\n', encoding="ascii")
    for op in ("fsync", "msync"):
        disk = raw / f"{op}-io.img"
        original = b"buffer!".ljust(BLOCK, b"\0")
        base, _ = WORKLOAD["format_v7"](source, disk, 32, (b"mapped", original), path_cow=True)
        # The formatter seeds a protected sentinel. The fault fixture needs a writable inode.
        with disk.open("r+b") as writable:
            table = struct.unpack("<Q", read_at(writable, base*SECTOR+16, 8))[0]
            writable.seek(base*SECTOR+(table+1)*BLOCK+96)
            writable.write(struct.pack("<Q", 0o1644))
        with boot_v7(disk, logs / f"{op}-io.log", block_debug=config.relative_to(ROOT).as_posix()) as guest:
            shell_v7(guest)
            cut_after(guest, f"run -t 30 /boot/FSCHK.ELF v7-{op}-io", "PASS: v7 block write error reached caller")
        WORKLOAD["fsck"](disk, compiler)
        if read_file(disk, "mapped")[0] != original:
            raise RuntimeError(f"{op} changed the file despite a block write error")
        print(f"PASS: injected block write error reached {op}; prior bytes survived")


def boot_partition(source, target):
    """Swap only the boot partition and its MBR row. /data stays attached to the same disk."""
    with source.open("rb") as src, target.open("r+b") as dst:
        row = read_at(src, 446, 16)
        start, count = struct.unpack_from("<II", row, 8)
        data_start = struct.unpack("<I", read_at(dst, 470, 4))[0]
        if row[4] not in (0x0b, 0x0c, 0xef) or not count or start < 2048 or start+count > data_start:
            raise ValueError("Boot partition would overlap /data")
        dst.seek(446)
        dst.write(row)
        dst.seek(start*SECTOR)
        src.seek(start*SECTOR)
        remaining = count*SECTOR
        while remaining:
            chunk = src.read(min(remaining, 1024*1024))
            if not chunk:
                raise ValueError("Truncated boot partition")
            dst.write(chunk)
            remaining -= len(chunk)


def interchange(source, compiler, logs, raw, packages=None):
    disk = raw / "handoff.img"
    WORKLOAD["format_v7"](source, disk, 32, path_cow=True)
    if packages is None:
        sources = {"aarch64": source, **{arch: ROOT/path for arch, path in ARCH_TEST["DISKS"].items()}}
        kernels = {}
    else:
        sources = {arch: package[0] for arch, package in packages.items()}
        kernels = {arch: package[1] for arch, package in packages.items()}
    previous = None
    for i, arch in enumerate(("aarch64", "riscv64", "x86_64", "aarch64")):
        boot_partition(sources[arch], disk)
        with ARCH_TEST["start"](arch, disk, logs / f"handoff-{i}-{arch}.log", kernels.get(arch)) as guest:
            if arch == "aarch64":
                shell_v7(guest)
            else:
                guest.wait("OurOS EL0 shell.", 60)
            if previous:
                guest.expect("cat /data/handoff", rf"^{previous}(?:\s*user:.*)?$")
            value = f"handoff-{i}-{arch}"
            guest.expect(f"write /data/handoff {value} && echo handoff-written", r"^handoff-written$")
            if i == 0:
                guest.app("run /boot/OSCTL.ELF chmod 640 /data/handoff")
                guest.app("run /boot/OSCTL.ELF chown 1234 456 /data/handoff")
            guest.expect("sync && echo handoff-synced", r"^handoff-synced$")
            ARCH_TEST["stop"](guest, arch)
        WORKLOAD["fsck"](disk, compiler)
        contents, current = read_file(disk, "handoff")
        if contents != value.encode() or current != (0o1640, 1234, 456):
            raise RuntimeError(f"Unexpected filesystem data or credentials after {arch}: {contents!r}, {current}")
        previous = value
    print("PASS: one checked v7 disk made AArch64 -> RV64 -> x86_64 -> AArch64 handoffs")


def feature_matrix(source, compiler, logs, raw):
    sources = {"aarch64": source, **{arch: ROOT/path for arch, path in ARCH_TEST["DISKS"].items()}}
    for features in (0, 7, 15, 0x80000007):
        supported = features in (0, 7, 15)
        writable = features in (7, 15)
        disk = raw / f"feature-{features}.img"
        first, blocks = WORKLOAD["format_v7"](source, disk, 32, (b"sentinel", b"feature-seed"),
            path_cow=True, large_index=features==15)
        with disk.open("r+b") as image:
            image.seek(first*SECTOR+64)
            image.write(struct.pack("<Q", features))
            if features==0:
                # The formatter creates an owned, single-extent sentinel.
                # A legacy inode has no owner fields and the first row
                # uses the same first three words without a checksum.
                table = struct.unpack("<Q", read_at(image, first*SECTOR+16, 8))[0]
                image.seek(first*SECTOR+(table+1)*BLOCK+96)
                image.write(bytes(24))
        offset, size = first*SECTOR, blocks*BLOCK
        with disk.open("rb") as image:
            baseline = read_at(image, offset, size)
        previous = "feature-seed"
        for arch in ("aarch64", "riscv64", "x86_64"):
            boot_partition(sources[arch], disk)
            with ARCH_TEST["start"](arch, disk, logs / f"feature-{features}-{arch}.log", serial_socket=True) as guest:
                if arch=="aarch64":
                    guest.boot(data_expected="/data: OurFS v7" if supported else "Data mount failed",
                               enable_v7=writable)
                    guest.expect("appshell", "OurOS EL0 shell")
                else:
                    if supported:
                        guest.wait("persistent /data: OurFS v7 " + ("writable" if writable else "read-only"))
                    else:
                        guest.wait(r"persistent /data:? unavailable")
                    guest.wait("OurOS EL0 shell.")
                path = "/data/sentinel" if previous=="feature-seed" else "/data/handoff"
                if supported:
                    guest.expect(f"cat {path}", rf"^{previous}(?:\s*user:.*)?$")
                if writable:
                    value = f"feature-{arch}"
                    guest.expect(f"write /data/handoff {value} && echo v7-write-ok", r"^v7-write-ok$")
                    previous = value
                else:
                    guest.expect("write /data/rejected blocked && echo v7-write-ok",
                                 r"^.*(?:failed|unavailable|read-only).*$")
                ARCH_TEST["stop"](guest, arch)
            if writable:
                WORKLOAD["fsck"](disk, compiler)
                if read_file(disk, "handoff")[0] != previous.encode():
                    raise RuntimeError(f"Feature {features}: persistent handoff from {arch} failed")
            else:
                with disk.open("rb") as image:
                    if read_at(image, offset, size)!=baseline:
                        raise RuntimeError(f"Feature {features}: {arch} wrote the protected data partition")
            print(f"PASS: {arch} feature {features:#x}: " +
                  ("read/write" if writable else "read-only" if supported else "refused without writes"), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    suite = parser.add_mutually_exclusive_group()
    suite.add_argument("--interchange", action="store_true")
    suite.add_argument("--feature-matrix", action="store_true")
    args = parser.parse_args()
    parent = ROOT / "build/handoff-test/v7-scale"
    parent.mkdir(parents=True, exist_ok=True)
    logs = Path(tempfile.mkdtemp(dir=parent))
    print(f"UART logs: {logs}", flush=True)
    with tempfile.TemporaryDirectory(dir=logs) as directory:
        test = feature_matrix if args.feature_matrix else interchange if args.interchange else scale
        test(args.source, args.host_compiler, logs, Path(directory))


if __name__ == "__main__":
    main()
