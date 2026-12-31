"""Cut power during concurrent v7 updates and compare recovered files to a host model."""

import argparse
import hashlib
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
format_v7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
EVENT = re.compile(r"^v7 (publish|durable) worker=([01]) generation=(\d+)$")


def digest(worker, generation):
    return hashlib.sha256(bytes(
        ((worker*97+generation*29+i*13) & 255) ^ (0x5a if i >= 4096 else 0)
        for i in range(8192))).hexdigest()


def record(lines, published, durable):
    for line in lines:
        event = EVENT.fullmatch(line)
        if event is None:
            continue
        action, worker, generation = event.groups()
        worker, generation = int(worker), int(generation)
        if action == "publish":
            published[worker].add(generation)
        else:
            if generation not in published[worker]:
                raise RuntimeError("A durability marker preceded its publication marker")
            durable[worker] = max(durable[worker], generation)


def fsck(disk, compiler):
    with disk.open("rb") as data:
        mbr = data.read(512)
        data.seek(0, 2)
        layout = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
        start, sectors = layout["data_partition"](mbr, data.tell() // 512)
        data.seek(start * 512)
        magic, blocks, inodes, bitmap, _, _, journal, journal_sectors = struct.unpack("<8s7Q", data.read(64))
    home = min(inodes, bitmap) * 8
    if magic != b"OUROSFV7" or not 0 < home < blocks*8 <= sectors or not 2 <= journal_sectors <= 57:
        raise ValueError("invalid v7 volume or journal geometry")
    result = subprocess.run([
        "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ROOT / "scripts/fsck-v7.ps1"),
        "-Image", str(disk), "-VolumeLba", str(start), "-JournalLba", str(start+journal),
        "-JournalSectors", str(journal_sectors), "-HomeFirstLba", str(start+home),
        "-HomeSectors", str(blocks*8-home), "-HostCompiler", str(compiler.resolve()),
    ], check=True, stdout=subprocess.PIPE, text=True)
    print(result.stdout, end="")
    return result.stdout


def start_shell(guest, queued=False):
    if queued:
        guest.expect("smpstart", "Secondary CPUs online=3")
        guest.expect("smpirq on", "Secondary SGI routes ready")
    guest.expect("appsmpshell" if queued else "appshell", "OurOS EL0 shell")


def check(guest, published, durable, queued=False):
    guest.boot(data_expected="/data: OurFS v7", enable_v7=True)
    guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
    start_shell(guest, queued)
    for worker in range(2):
        got = guest.expect(f"cat /data/v7-work/result{worker} | hash", r"^([0-9a-f]{64})\s*$").group(1)
        guest.wait(r"^pipeline exit=0$")
        expected = {digest(worker, gen) for gen in published[worker] if gen >= durable[worker]}
        if got not in expected:
            raise RuntimeError(f"Worker {worker} recovered invalid contents {got} after durable generation {durable[worker]}")


def dirty_budget(source, qemu, kernel, disk, logs):
    format_v7(source, disk, 32, data_mib=192, path_cow=True, large_index=True)
    with Guest(qemu, kernel, disk, 0, logs / "dirty-budget.log", smp=4) as guest:
        guest.boot(data_expected="/data: OurFS v7", enable_v7=True)
        guest.expect("smpstart", "Secondary CPUs online=3")
        guest.expect("smpirq on", "Secondary SGI routes ready")
        guest.expect("appsmpshell", "OurOS EL0 shell")
        result = guest.expect("run -t 60 /boot/MMAPCHK.ELF budget", r"^child exit=(\d+)$", 70)
        passed = "PASS: shared dirty-page pressure, alias rearming, msync and fsync."
        if result[1] != "0" or passed not in guest.lines:
            try:
                guest.expect("exit", "App resources restored", 10)
                guest.expect("storageinfo", r"^xHCI event_type=", 10)
                guest.expect("datainfo", r"^/data:", 10)
            except (OSError, RuntimeError) as error:
                guest.lines.append(f"Diagnostic collection failed: {error}")
            details = "\n".join(guest.lines[-35:])
            raise RuntimeError(f"MMAPCHK dirty-budget failed (exit {result[1]}). See {guest.log}\n{details}")
        guest.expect("exit", "App resources restored")
        mapped = guest.expect("fileinfo", r"^Page cache .*\bmapped=(\d+)$")
        if int(mapped[1]) < 34:
            raise RuntimeError(f"Expected 34 pages from the v7 cache, recorded {mapped[1]}. See {guest.log}")
        guest.process.kill()
    expected = bytearray(34*4096)
    for i in range(34):
        expected[i*4096] = i+101
    with Guest(qemu, kernel, disk, 0, logs / "dirty-budget-reopen.log") as guest:
        guest.boot(data_expected="/data: OurFS v7", enable_v7=True)
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.expect("appshell", "OurOS EL0 shell")
        guest.expect("sha256 /data/dirty-budget", rf"^{hashlib.sha256(expected).hexdigest()}  /data/dirty-budget$")
        guest.expect("exit", "App resources restored")
        guest.poweroff()
    print("PASS: 34 shared cache pages crossed the 32-page dirty budget and survived restart.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--cuts", type=int, default=4, choices=range(1, 21))
    parser.add_argument("--queued", action="store_true", help="Run the cut workload through the VirtIO storage lane")
    parser.add_argument("--compressed", action="store_true", help="Use the compressed v7 extent format")
    args = parser.parse_args()
    logs = ROOT / "build/handoff-test/v7-workload"
    logs.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=logs))
    kernel = ROOT / "build/handoff-test/kernel.bin"
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    published, durable = [set(), set()], [0, 0]
    options = dict(smp=4, virtio_storage=True, serial_socket=True) if args.queued else {}
    with tempfile.TemporaryDirectory(dir=work) as raw:
        if not args.queued and not args.compressed:
            dirty_budget(args.source, qemu, kernel, Path(raw) / "dirty-budget.img", work)
        disk = Path(raw) / "workload.img"
        format_v7(args.source, disk, 32, path_cow=args.queued or args.compressed, compressed=args.compressed)
        with Guest(qemu, kernel, disk, 0, work / "baseline.log", **options) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            start_shell(guest, args.queued)
            if args.queued:
                guest.app("run -t 30 /boot/FSCHK.ELF v7-large", r"^PASS: v7 sparse 16 MiB file")
            guest.expect("mkdir /data/v7-work && echo workspace-ready", r"^workspace-ready$")
            status = guest.expect("run -t 30 /boot/FSCHK.ELF v7-work 1", r"^child exit=(\d+)$", 45)
            if status.group(1) != "0":
                raise RuntimeError(f"Workload failed with exit {status.group(1)}. See {guest.log}")
            guest.expect("exit", "App resources restored")
            if args.queued:
                # Four positioned writes from v7-large, then 128 numbered writes.
                guest.expect("waitinfo", r"^Storage writes queued=132 completed=132 cancelled=0 overlap=\d+ pending=0 ")
            guest.poweroff()
        record(guest.lines, published, durable)
        if durable != [4, 4]:
            raise RuntimeError(f"Baseline workers did not finish: {durable}")

        for attempt in range(1, args.cuts+1):
            with Guest(qemu, kernel, disk, 0, work / f"cut-{attempt}.log", **options) as guest:
                check(guest, published, durable, args.queued)
                guest.send(f"run -t 30 /boot/FSCHK.ELF v7-work {attempt*10}")
                stage = "publish" if attempt % 2 else "durable"
                guest.wait(rf"^v7 {stage} worker={attempt % 2} generation={attempt*10}$", 45)
                guest.process.kill()
            record(guest.lines, published, durable)
            with Guest(qemu, kernel, disk, 0, work / f"recover-{attempt}.log", **options) as guest:
                check(guest, published, durable)
                guest.expect("exit", "App resources restored")
                guest.poweroff()
            fsck(disk, args.host_compiler)
    print(f"PASS: {args.cuts} abrupt stops during concurrent writes, mmap updates, fsync and rename. Logs: {work}")


if __name__ == "__main__":
    main()
