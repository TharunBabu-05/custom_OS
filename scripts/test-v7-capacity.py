"""Exercise indexed v7 and streamed writes through the AArch64 guest."""

import argparse
import hashlib
from pathlib import Path
import re
import runpy
import tempfile


ROOT = Path(__file__).resolve().parents[1]
HELPERS = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
SIZE = 128*1024*1024


def verify(source, compiler, output, *, snapshot_only=False):
    helpers = HELPERS["WORKLOAD"]
    with tempfile.TemporaryDirectory(dir=output) as work:
        disk = Path(work) / "capacity.img"
        helpers["format_v7"](source, disk, 32, data_mib=192, path_cow=True, large_index=True)
        with HELPERS["boot_v7"](disk, output / "capacity-write.log", smp=4) as guest:
            HELPERS["shell_v7"](guest)
            guest.expect("mkdir /data/source && echo source-ready", r"^source-ready$")
            for n in range(25):
                marker = f"wrote-n{n:02d}"
                guest.expect(f"write /data/source/n{n:02d} sample && echo {marker}", rf"^{marker}$")
            guest.expect("snapshot /data/source /data/checkpoint && echo snapshot-ready", r"^snapshot-ready$", 65)
            guest.expect("cat /data/checkpoint/n24", r"^sample$")
            guest.expect("exit", r"^App resources restored")
            guest.expect("unsnapshot /data/checkpoint", r"^Snapshot removed\.$", 65)
            guest.expect("stat /data/checkpoint", "fs: path not found", 65)
            guest.expect("cat /data/source/n24", r"^sample$")
            if snapshot_only:
                guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
                guest.poweroff()
                helpers["fsck"](disk, compiler)
                print("PASS: v7 snapshot creation, readback and deletion.")
                return
            guest.expect("smpstart", "Secondary CPUs online=3")
            guest.expect("smpirq on", "Secondary SGI routes ready")
            guest.expect("appsmpshell", "OurOS EL0 shell")
            guest.app("run -t 30 /boot/FSCHK.ELF v7-lifetime", "PASS: v7 inode identity")
            guest.app("run -t 30 /boot/FSCHK.ELF v7-append", "PASS: v7 independent append")
            HELPERS["cut_after"](guest, "run -t 100 /boot/FSCHK.ELF v7-stream",
                                 "PASS: bounded writes and a 128 MiB sparse file", timeout=110)
        with HELPERS["boot_v7"](disk, output / "capacity-reopen.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("stat /data/stream", rf"type=file bytes={SIZE}")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.poweroff()
        helpers["fsck"](disk, compiler)
        expected = hashlib.sha256()
        chunk = 64*1024
        for i in range(32):
            expected.update(bytes([i+1])*chunk)
        zero = bytes(chunk)
        for _ in range(SIZE//chunk-33):
            expected.update(zero)
        expected.update(zero[:-4]+b"ta\0\0")
        payload, _ = HELPERS["read_file"](disk, "stream")
        assert len(payload) == SIZE and hashlib.sha256(payload).digest() == expected.digest()
        disk = Path(work) / "orphan.img"
        helpers["format_v7"](source, disk, 32, data_mib=32, path_cow=True, large_index=True)
        with HELPERS["boot_v7"](disk, output / "orphan-cut.log") as guest:
            HELPERS["shell_v7"](guest)
            HELPERS["cut_after"](guest, "run -t 30 /boot/FSCHK.ELF v7-orphan-cut",
                                 r"PASS: v7 detached inode held open across the cut fixture\.")
        before = helpers["fsck"](disk, compiler)
        with HELPERS["boot_v7"](disk, output / "orphan-reopen.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("cat /data/renamed", r"^third$")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.poweroff()
        after = helpers["fsck"](disk, compiler)
        pattern = HELPERS["SPACE"]
        assert int(re.search(pattern, before).group(2)) > int(re.search(pattern, after).group(2))
        print("PASS: v7 reboot reclaimed the open orphan and preserved the replacement.")
        print("PASS: indexed snapshot deletion, bounded guest writes, 128 MiB retention across a QEMU cut and independent host SHA-256.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--snapshot-only", action="store_true")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/v7-capacity")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    verify(args.image, args.host_compiler, args.output, snapshot_only=args.snapshot_only)
