"""Validate incremental snapshots and restartable scrubs against independent records."""
import argparse
import hashlib
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
BACKUP = runpy.run_path(str(ROOT / "scripts/backup-v7-incremental.py"))
SCRUB = runpy.run_path(str(ROOT / "scripts/scrub-v7.py"))
TOOLS = BACKUP["TOOLS"]
WORK = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def file_record(path, data):
    hexpath = path.encode().hex()
    record = f"F 416 1001 1002 {len(data)} {hexpath}\n"
    for offset in range(0, len(data), 4096):
        page = data[offset:offset+4096]
        if any(page):
            record += f"B {offset} {page.hex()}\n"
    return record + f"H {hashlib.sha256(data).hexdigest()}\n"


def seed(disk, helper, work, sparse):
    records = work / "seed.records"
    records.write_bytes(("D 493 0 0 0 2f\nD 493 0 0 0 2f6c697665\n" +
                         file_record("/live/keep", b"original") +
                         file_record("/live/drop", b"deleted") +
                         file_record("/live/sparse", sparse)).encode())
    with records.open("rb") as stream:
        TOOLS["transfer"](helper, "restore", disk, stream)


def independent_manifest(path):
    entries = {}
    for line in path.read_text(encoding="ascii").splitlines():
        tag, *parts = line.split()
        if tag in ("D", "F"):
            mode, uid, gid, size = map(int, parts[:4])
            name = bytes.fromhex(parts[4]).decode()
            entries[name] = (tag, mode, uid, gid, bytearray(size), [])
        elif tag == "B":
            offset, content = int(parts[0]), bytes.fromhex(parts[1])
            entries[name][4][offset:offset+len(content)] = content
            entries[name][5].append(offset)
        else:
            assert tag == "H" and hashlib.sha256(entries[name][4]).hexdigest() == parts[0]
    return entries


def snapshot_test(disk, args, work, helper):
    sparse = b"head" + bytes(8192 - 4) + b"tail"
    seed(disk, helper, work, sparse)
    with WORK["Guest"](QEMU, args.kernel, disk, 0, args.output / "snapshot-source.log") as g:
        g.boot(data_expected="/data: OurFS v7")
        g.expect("appshell", "OurOS EL0 shell")
        for command in ("snapshot /data/live /data/snap0", "mv /data/live/keep /data/live/moved",
                        "rm /data/live/drop", "snapshot /data/live /data/snap1",
                        "echo growth >> /data/live/sparse", "snapshot /data/live /data/snap2"):
            g.expect(command + " && echo ready", "^ready$")
        g.expect("exit", "App resources restored")
        g.poweroff()
    archives = []
    counts = []
    for n in range(3):
        archive = args.output / f"snapshot{n}.zip"
        counts.append(BACKUP["save"](disk, f"/snap{n}", archive, archives, args.host_compiler))
        archives.append(archive)
    assert all(0 < delta < counts[0] for delta in counts[1:]), counts
    bad = work / "missing-object.zip"
    with ZipFile(archives[2]) as original, ZipFile(bad, "x") as broken:
        members = original.namelist()
        removed = next(name for name in members if name.startswith("objects/"))
        for name in members:
            if name != removed:
                broken.writestr(name, original.read(name))
    restored = work / "restored.img"
    try:
        BACKUP["restore"]([*archives[:2], bad], disk, restored, args.host_compiler)
    except ValueError as error:
        assert "Missing snapshot object" in str(error)
    else:
        raise AssertionError("Missing object accepted")
    assert not restored.exists()
    BACKUP["restore"](archives, disk, restored, args.host_compiler)
    output = work / "restored.records"
    with output.open("wb") as stream:
        TOOLS["transfer"](helper, "export", restored, stream)
    entries = independent_manifest(output)
    assert set(entries) == {"/", "/moved", "/sparse"}
    assert entries["/moved"] == ("F", 416, 1001, 1002, b"original", [0])
    assert entries["/sparse"] == ("F", 416, 1001, 1002, sparse+b"growth\n", [0, 8192])
    print("PASS: full snapshot and two deltas restored rename, delete, sparse growth and ownership.")
    return restored


def scrub_test(image, args, work, helper):
    checkpoint = work / "checkpoint.json"
    positions = []
    for _ in range(100):
        cursor, reads = SCRUB["sweep"](image, checkpoint, 32, helper)
        assert 0 < reads <= 32
        positions.append(tuple(map(int, cursor.split(":")[:2])))
        if cursor.endswith(":1"):
            break
    else:
        raise AssertionError("Scrub did not finish")
    assert len(positions)>1 and positions==sorted(set(positions))
    assert SCRUB["sweep"](image, checkpoint, 32, helper)[1] == 0
    damaged = work / "damaged.img"
    shutil.copyfile(image, damaged)
    first, sectors = TOOLS["geometry"](damaged)
    # Resolve the physical block independently by inspecting each reachable inode.
    maintenance = runpy.run_path(str(ROOT / "scripts/test-v7-maintenance.py"))
    inspection = maintenance["fsck"](damaged, args.host_compiler, "-Inode", "2")
    block = int(re.search(r"block=(\d+) logical=0 role=data", inspection)[1])
    with damaged.open("r+b") as stream:
        stream.seek((first + 8*block)*512)
        stream.write(b"broken")
    owners = subprocess.check_output([str(helper), "owners", str(damaged), str(first), str(sectors), str(block)],
                                     text=True)
    assert "path=/moved" in owners
    try:
        SCRUB["sweep"](damaged, work / "bad.json", 512, helper)
    except ValueError as error:
        assert f"physical_block={block} path=/moved" in str(error), error
    else:
        raise AssertionError("Damaged data passed scrub")
    print("PASS: sector-budgeted resume, physical corruption detection and path attribution.")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path)
    cli.add_argument("--host-compiler", type=Path, required=True)
    cli.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        work = Path(tmp)
        helper = TOOLS["compile_helper"](work, args.host_compiler)
        disk = work / "snapshots.img"
        WORK["format_v7"](args.source, disk, 32, data_mib=16, path_cow=True, large_index=True)
        scrub_test(snapshot_test(disk, args, work, helper), args, work, helper)


if __name__ == "__main__":
    main()
