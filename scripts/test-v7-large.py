"""Write, cut and check a dense 4 GiB file on a VirtIO OurFS v7 disk (task 568).

The test copies the fixture image with a fresh wide-file v7 /data sized for
the file, then writes /data/large with `PERF.ELF dense-write` in slices from
the kernel monitor. QEMU is killed after the first half of the slices and
after the last one. Each slice syncs before it reports, so the file must
survive both stops. Every mount validates all stored blocks, so the test
reports mount times. After the second restart the guest checks every word
of the file and powers off. On the host, fsck-v7 checks the volume and the
SHA-256 seal of every data block and lists the file's blocks. The test
rebuilds the file from that list, compares the SHA-256 of each GiB with the
expected pattern, and reports the physical runs per GiB.
"""

import argparse
from array import array
import hashlib
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
MKFS = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
SALT = 0x4f7552465337d000  # DENSE_SALT in user/applications/perf.c
SECTOR, BLOCK, MIB, GIB = 512, 4096, 1 << 20, 1 << 30
SPACE = r"v7 blocks reserved=(\d+) allocated=(\d+) free=(\d+)"
PROGRESS = re.compile(r"^perf: dense (?:wrote|checked) (\d+) MiB$")
LISTED = re.compile(r"^inode=2 name=large block=(\d+) logical=(\d+) role=(data|extent)$", re.M)


def expected(start, size):
    """The bytes PERF.ELF writes at START: each 8-byte word is its file offset plus SALT."""
    words = array("Q", range(SALT + start, SALT + start + size, 8))
    if sys.byteorder != "little":
        words.byteswap()
    return words.tobytes()


def start(disk, log):
    return Guest(ROOT / ".dist/qemu/qemu-system-aarch64.exe", ROOT / "build/handoff-test/kernel.bin", disk, 0, log,
                 virtio_storage=True, serial_socket=True)


def perf(guest, mode, first, count):
    """Run one PERF.ELF slice from the monitor. Return its PERF record, which follows the slice's sync."""
    guest.send(f"appterm 3600 /boot/PERF.ELF {mode} /data/large {first} {count}")
    while True:
        line = guest.wait(r"^perf: |^PERF \{|\bstate=exited code=", 3600).string
        if line.startswith("PERF "):
            break
        progress = PROGRESS.match(line)
        if progress is None:
            raise RuntimeError(f"PERF.ELF {mode} {first} {count}: {line}. See {guest.log}")
        if int(progress[1]) % 256 == 0:
            print(f"{mode}: {progress[1]} MiB", flush=True)
    record = json.loads(line[5:])
    if record["name"] != mode or record["amount"] != count * MIB:
        raise RuntimeError(f"Unexpected PERF record {record}. See {guest.log}")
    return record


def finish(guest):
    guest.wait(r"\bstate=exited code=0\b", 60)
    guest.wait("App resources restored", 60)


def listing(disk, compiler, first, blocks):
    """Check the volume offline and list the blocks of inode 2 (/data/large)."""
    home = MKFS["INODE_START"] * MKFS["BLOCK_SECTORS"]
    result = subprocess.run([
        "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ROOT / "scripts/fsck-v7.ps1"),
        "-Image", str(disk), "-VolumeLba", str(first), "-JournalLba", str(first + MKFS["JOURNAL_START"]),
        "-JournalSectors", str(MKFS["JOURNAL_SECTORS"]), "-HomeFirstLba", str(first + home),
        "-HomeSectors", str(blocks * MKFS["BLOCK_SECTORS"] - home), "-HostCompiler", str(compiler.resolve()),
        "-Inode", "2",
    ], check=True, stdout=subprocess.PIPE, text=True)
    summary = [line for line in result.stdout.splitlines() if not line.startswith("inode=2 name=")]
    print("\n".join(summary), flush=True)
    if "inode=2 parent=1 name=large" not in summary or "Shared extent leaves and data-block SHA-256 verified." not in summary:
        raise RuntimeError("fsck-v7 did not verify /data/large and its data-block seals")
    return result.stdout


def block_map(text, size):
    """Map each logical block of the file to its physical block and count the tree blocks."""
    count = size // BLOCK
    physical, seen, tree = array("Q", bytes(8 * count)), bytearray(count), 0
    for block, logical, role in LISTED.findall(text):
        if role == "extent":
            tree += 1
            continue
        logical = int(logical)
        if logical >= count or seen[logical]:
            raise RuntimeError(f"Unexpected or repeated data block at logical {logical}")
        seen[logical] = 1
        physical[logical] = int(block)
    if not all(seen):
        raise RuntimeError(f"fsck-v7 listed {sum(seen)} of {count} data blocks")
    runs = 1 + sum(physical[i] != physical[i - 1] + 1 for i in range(1, count))
    return physical, tree, runs


def host_digests(disk, first, physical, size):
    """Read the file from the image through its block map and compare SHA-256 digests per GiB."""
    whole, digests = hashlib.sha256(), []
    with disk.open("rb") as image:
        for chunk in range(0, size, GIB):
            end = min(size, chunk + GIB)
            actual, wanted = hashlib.sha256(), hashlib.sha256()
            logical, last = chunk // BLOCK, end // BLOCK
            while logical < last:
                run = 1
                limit = min(last - logical, MIB // BLOCK)
                while run < limit and physical[logical + run] == physical[logical] + run:
                    run += 1
                image.seek(first * SECTOR + physical[logical] * BLOCK)
                data = image.read(run * BLOCK)
                if len(data) != run * BLOCK:
                    raise ValueError("Short image read")
                actual.update(data)
                whole.update(data)
                logical += run
            for at in range(chunk, end, MIB):
                wanted.update(expected(at, min(MIB, end - at)))
            if actual.digest() != wanted.digest():
                raise RuntimeError(f"SHA-256 of bytes {chunk}..{end} differs from the expected pattern")
            digests.append(actual.hexdigest())
    return whole.hexdigest(), digests


def mount(guest, stored_mib):
    """Boot and mount /data writable. The mount validates every stored block, so allow 0.5 s per MiB."""
    began = time.monotonic()
    guest.boot(data_expected="/data: OurFS v7 read-only", enable_v7=True, data_timeout=60 + stored_mib // 2)
    took = time.monotonic() - began
    print(f"Mounted /data with {stored_mib} MiB stored in {took:.0f} s.", flush=True)
    return round(took)


def run(source, compiler, output, mib, slice_mib):
    slices = [(at, min(slice_mib, mib - at)) for at in range(0, mib, slice_mib)]
    half, size, began = (len(slices) + 1) // 2, mib * MIB, time.monotonic()
    seconds, mounts = {"dense-write": 0.0, "dense-check": 0.0}, []
    with tempfile.TemporaryDirectory(dir=output) as work:
        disk = Path(work) / "large.img"
        first, blocks = MKFS["format_copy"](source, disk, 32, data_mib=mib * 5 // 4 + 64, wide_files=True)
        for phase, part in enumerate((slices[:half], slices[half:])):
            with start(disk, output / f"write-{phase}.log") as guest:
                mounts.append(mount(guest, part[0][0]))
                for i, (at, count) in enumerate(part):
                    seconds["dense-write"] += perf(guest, "dense-write", at, count)["us"] / 1e6
                    if i + 1 < len(part):
                        finish(guest)
                # The last slice synced before its record. Cut power there.
                guest.process.kill()
            print(f"PASS: QEMU stopped abruptly after {part[-1][0] + part[-1][1]} MiB.", flush=True)
        with start(disk, output / "check.log") as guest:
            mounts.append(mount(guest, mib))
            guest.expect("stat /data/large", rf"type=file bytes={size}\b")
            for at, count in slices:
                seconds["dense-check"] += perf(guest, "dense-check", at, count)["us"] / 1e6
                finish(guest)
            live = guest.expect("datainfo", SPACE).groups()
            guest.poweroff()
        print(f"PASS: the guest read back and checked all {mib} MiB after restart.", flush=True)
        text = listing(disk, compiler, first, blocks)
        offline = re.search(SPACE, text)
        if offline is None or offline.groups() != live:
            raise RuntimeError("Mounted and offline space totals differ")
        physical, tree, runs = block_map(text, size)
        digest, digests = host_digests(disk, first, physical, size)
    gib = size / GIB
    report = {
        "mib": mib, "slices": len(slices), "file_sha256": digest, "gib_sha256": digests,
        "data_blocks": size // BLOCK, "tree_blocks": tree, "runs": runs, "runs_per_gib": round(runs / gib, 1),
        "write_mib_s": round(mib / seconds["dense-write"], 2),
        "check_mib_s": round(mib / seconds["dense-check"], 2),
        "mount_s": mounts, "elapsed_s": round(time.monotonic() - began),
    }
    (output / "large.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS: a {mib} MiB dense file on a VirtIO v7 disk survived two abrupt stops, was checked in the guest, "
          f"matched the expected SHA-256 of each GiB on the host (file {digest[:16]}...) and passed fsck-v7. "
          f"It has {runs} physical runs ({report['runs_per_gib']} per GiB) and {tree} tree blocks for "
          f"{size // BLOCK} data blocks. Write {report['write_mib_s']} MiB/s, check {report['check_mib_s']} MiB/s, "
          f"mounts {'/'.join(map(str, mounts))} s, {report['elapsed_s']} s total.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--mib", type=int, default=4096, help="file size in MiB (default 4096)")
    parser.add_argument("--slice-mib", type=int, default=1024, help="MiB per PERF.ELF run (default 1024)")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/v7-large")
    args = parser.parse_args()
    if not 1 <= args.slice_mib <= 2048 or not args.slice_mib < args.mib <= 8192:
        parser.error("use 1 to 2048 MiB slices and a file of more than one slice, up to 8192 MiB")
    args.output.mkdir(parents=True, exist_ok=True)
    run(args.image, args.host_compiler, args.output, args.mib, args.slice_mib)
