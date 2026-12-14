"""Exercise indexed v7 and streamed writes through the AArch64 guest."""

import argparse
import hashlib
from pathlib import Path
import runpy
import tempfile


ROOT = Path(__file__).resolve().parents[1]
HELPERS = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
SIZE = 128*1024*1024


def verify(source, compiler, output):
    helpers = HELPERS["WORKLOAD"]
    with tempfile.TemporaryDirectory(dir=output) as work:
        disk = Path(work) / "capacity.img"
        helpers["format_v7"](source, disk, 32, data_mib=192, path_cow=True, large_index=True)
        with HELPERS["boot_v7"](disk, output / "capacity-write.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("mkdir /data/source", r"^> mkdir /data/source$")
            for n in range(25):
                guest.send(f"write /data/source/n{n:02d} sample")
            guest.expect("snapshot /data/source /data/checkpoint", r"^> snapshot /data/source /data/checkpoint$", 65)
            guest.expect("cat /data/checkpoint/n24", r"^sample$")
            guest.expect("unsnapshot /data/checkpoint", r"^Snapshot removed\.$", 65)
            guest.expect("stat /data/checkpoint", "fs: path not found", 65)
            guest.expect("cat /data/source/n24", r"^sample$")
            guest.expect("appshell", "OurOS EL0 shell")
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
        print("PASS: indexed snapshot deletion, bounded guest writes, 128 MiB retention across a QEMU cut and independent host SHA-256.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    args = parser.parse_args()
    output = ROOT / "build/handoff-test/v7-capacity"
    output.mkdir(parents=True, exist_ok=True)
    verify(args.image, args.host_compiler, output)
