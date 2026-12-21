"""Check transient and persistent VirtIO read errors and crash recovery on a private disk."""

import argparse
import json
import os
from pathlib import Path
import runpy
import tempfile

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
project = runpy.run_path(str(ROOT / "scripts/read-support-bundle.py"))["project"]


def verify(source, kernel, output):
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw).resolve()
        disk = work / "recovery.img"
        format_disk(source, disk, 64, data_mib=16, large_index=True)
        config = work / "read-once.conf"
        config.write_text(
            '[inject-error]\nevent = "read_aio"\nerrno = "5"\nonce = "on"\n'
            f'sector = "{disk.stat().st_size // 512 - 1}"\n',
            encoding="ascii",
        )
        persistent = work / "read-persistent.conf"
        persistent.write_text(config.read_text(encoding="ascii").replace('once = "on"\n', ""), encoding="ascii")
        with Guest(QEMU, kernel, disk, 0, output / "capture.log", virtio_storage=True,
                   block_debug=Path(os.path.relpath(config)).as_posix()) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("blkdiag read", "VirtIO block diagnostic read passed")
            counts = guest.wait(r"VirtIO block requests=(\d+) completed=(\d+) failed=(\d+) cancelled=(\d+) retries=(\d+) restarts=(\d+) .*initial=controller/card I/O error result=ok")
            submitted, completed, failed, cancelled, retries, restarts = map(int, counts.groups())
            if (submitted, failed, cancelled, retries, restarts) != (completed, 0, 0, 1, 1):
                raise RuntimeError(f"Unexpected request accounting: {counts[0]}")
            guest.wait(r"VirtIO block last recovery \d+ opcode=0 .* retried=yes initial=controller/card I/O error result=ok")
            guest.expect("crash on", "Persistent crash capture enabled")
            guest.expect("trace start", "Trace recording")
            guest.expect("appterm 2 /boot/FAULT.ELF", "App resources restored")
            guest.wait("Crash summary saved")
            guest.poweroff()
        with Guest(QEMU, kernel, disk, 0, output / "persistent-error.log", virtio_storage=True,
                   block_debug=Path(os.path.relpath(persistent)).as_posix()) as guest:
            guest.boot(data_expected="/data: OurFS v7", enable_v7=False)
            guest.expect("blkdiag read", "VirtIO block diagnostic read failed", timeout=10)
            counts = guest.wait(r"VirtIO block requests=(\d+) completed=(\d+) failed=1 cancelled=0 retries=1 restarts=1 .*initial=controller/card I/O error result=controller/card I/O error")
            if int(counts[1]) != int(counts[2]) + 1:
                raise RuntimeError(f"Unbalanced persistent failure: {counts[0]}")
            guest.poweroff()
        with Guest(QEMU, kernel, disk, 0, output / "recovery.log", virtio_storage=True) as guest:
            guest.boot(data_expected="/data: OurFS v7", enable_v7=False)
            guest.expect("blkdiag read", "VirtIO block diagnostic read passed")
            guest.expect("bootstats", "Boot timing origin=kernel_entry")
            guest.expect("crashinfo", "Crash summary v1 component=/boot/FAULT.ELF")
            guest.wait(r"Crash marker cpu=\d+ tick=\d+ kind=\d+ code=\d+")
            guest.expect("crash on", "Persistent crash capture enabled")
            guest.expect("appterm 2 /boot/FAULT.ELF", "App resources restored")
            guest.expect("crashinfo", "Crash summary v1 component=/boot/FAULT.ELF")
            guest.wait(r"Crash marker cpu=\d+ tick=\d+ kind=\d+ code=\d+")
            if any("Crash summary saved" in line for line in guest.lines):
                raise RuntimeError("The recovery check wrote to its read-only data volume")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            guest.poweroff()
        profile = json.loads((ROOT / "boards/profiles/aarch64-qemu-virt.json").read_text(encoding="utf-8"))
        support = project(profile, (output / "recovery.log").read_text(encoding="utf-8").splitlines())
        if not support["crash_identifiers"]:
            raise RuntimeError("support bundle did not retain a crash class")
        (output / "support.json").write_text(json.dumps(support, indent=2) + "\n", encoding="utf-8")
    print("PASS: bounded transient and persistent VirtIO errors, clean reboot, read-only crash recovery and support export.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/runtime-recovery")
    parser.add_argument("--cycles", type=int, default=1)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    if not 1 <= args.cycles <= 20:
        parser.error("--cycles must be 1..20")
    for index in range(args.cycles):
        output = args.output.resolve() if args.cycles == 1 else args.output.resolve() / f"cycle-{index+1:02d}"
        output.mkdir(exist_ok=args.cycles == 1)
        verify(args.source.resolve(), args.kernel.resolve(), output)
