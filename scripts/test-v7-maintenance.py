"""Exercise quota recovery, online snapshot reclaim and physical offsets beyond 4 GiB."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
V7 = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
WORK = V7["WORKLOAD"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
FAT = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))["Fat"]
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
SPARSE = runpy.run_path(str(ROOT / "scripts/backup-v7.py"))["sparse"]
BOUNDARY = 4 * 1024**3


def fsck(image, compiler, *args, success=True):
    with image.open("rb") as stream:
        stream.seek(470)
        first, _ = struct.unpack("<II", stream.read(8))
        stream.seek(first*512)
        _, blocks, inode, bitmap, _, _, journal, length = struct.unpack("<8s7Q", stream.read(64))
    home = min(inode, bitmap)*8
    result = subprocess.run([
        "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ROOT / "scripts/fsck-v7.ps1"),
        "-Image", str(image), "-VolumeLba", str(first), "-JournalLba", str(first+journal),
        "-JournalSectors", str(length), "-HomeFirstLba", str(first+home), "-HomeSectors", str(blocks*8-home),
        "-HostCompiler", str(compiler), *args,
    ], capture_output=True, text=True)
    if (result.returncode == 0) != success:
        raise RuntimeError(result.stdout+result.stderr)
    return result.stdout+result.stderr


def image_hash(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def quota_workers(source, disk, compiler, logs):
    work = disk.parent
    key = work / "fixture.key"
    openssl = REPO["default_openssl"]()
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    catalog = work / "quota.json"
    worker = str(ROOT / "build/apps/FSCHK.ELF")
    catalog.write_text(json.dumps({"packages": [
        {"name": name, "version": "1", "arch": "aarch64", "files": {"main.elf": worker}}
        for name in ("quotaone", "quotatwo")
    ]}), encoding="utf-8")
    repo, pin = REPO["build"](catalog, key, openssl, force_v2=True)
    FORMAT["format_copy"](source, disk, 32, data_mib=32, path_cow=True, large_index=True)
    with disk.open("r+b") as stream:
        stream.seek(454)
        FAT(stream, *struct.unpack("<II", stream.read(8))).add_file(b"QUOTA   OPR", repo)
    with V7["boot_v7"](disk, logs / "quota-workers.log") as g:
        V7["shell_v7"](g)
        for n in (1, 2):
            path = f"/data/user{n}"
            g.expect(f"mkdir {path} && echo done", "^done$")
            g.app(f"run /boot/OSCTL.ELF chown {1000+n} {2000+n} {path}")
            g.app(f"run /boot/OSCTL.ELF chmod 700 {path}")
        g.expect("exit", "App resources restored")
        g.expect(f"pkgtrust {pin}", "Package signing key pinned")
        for n, name in enumerate(("quotaone", "quotatwo"), 1):
            g.expect(f"dataquota /data/user{n} 1 {n}", f"Quota nodes=0/1 logical_blocks=0/{n}")
            g.expect(f"pkginstall /boot/QUOTA.OPR {name} 1", f"Package ready {name} 1")
        for n, name in enumerate(("quotaone", "quotatwo"), 1):
            args = f"{name} {1000+n} {2000+n} 256 1 v7-quota"
            g.expect(f"pkgservice {args}", "Package service started")
        for name in ("quotaone", "quotatwo"):
            g.expect(f"svc status {name}", r"^Service name=.*active=yes")
        for name in ("quotaone", "quotatwo"):
            for _ in range(60):
                status = g.expect(f"svc status {name}", r"^Service name=.*").group()
                if "active=no" in status:
                    assert "last_code=0 cleanup=ok" in status, status
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError(f"{name} did not exit")
        g.poweroff()
    with V7["boot_v7"](disk, logs / "quota-workers-reopen.log") as g:
        g.boot(data_expected="/data: OurFS v7")
        for n in (1, 2):
            g.expect(f"stat /data/user{n}/file", f"bytes={4096*n}")
            g.expect(f"dataquota /data/user{n}", f"Quota nodes=1/1 logical_blocks={n}/{n}")
        g.poweroff()
    for n in (1, 2):
        assert f"Quota nodes=1/1 logical_blocks={n}/{n}" in fsck(disk, compiler, "-Quota", f"/user{n}")
    print("PASS: overlapping writes under two UIDs, distinct block limits and persisted quota counts.")


def maintenance(source, disk, compiler, logs):
    FORMAT["format_copy"](source,disk,32,data_mib=32,path_cow=True,large_index=True)
    with V7["boot_v7"](disk,logs / "create.log") as g:
        V7["shell_v7"](g)
        for command in ("mkdir /data/a", "mkdir /data/b", "mkdir /data/source",
                        "write /data/source/one payload", "write /data/independent old"):
            g.expect(command+" && echo done", "^done$")
        for n in range(20):
            g.expect(f"write /data/source/n{n} payload && echo done", "^done$")
        g.expect("snapshot /data/source /data/checkpoint && echo done", "^done$")
        g.expect("exit","App resources restored")
        g.expect("dataquota /data/a 1 1","Quota nodes=0/1 logical_blocks=0/1")
        g.expect("dataquota /data/b 4 2","Quota nodes=0/4 logical_blocks=0/2")
        g.expect("appshell","OurOS EL0 shell")
        g.expect("reflink /data/source/one /data/a/clone && echo done", "^done$")
        g.expect("mkdir /data/a/empty || echo inode-quota-hit", "^inode-quota-hit$")
        g.expect("write /data/a/extra denied || echo quota-hit", "^quota-hit$")
        g.expect("mv /data/source/one /data/a/moved || echo quota-hit", "^quota-hit$")
        g.expect("mv /data/a/clone /data/b/clone && echo done", "^done$")
        g.expect("echo tail >> /data/b/clone && echo done", "^done$")
        g.expect("cat /data/source/one", "^payload$")
        g.expect("exit","App resources restored")
        observed=int(g.expect("snapshotinfo /data/checkpoint",r"Snapshot extent blocks shared=(\d+) exclusive=0").group(1))
        assert observed==42, observed
        g.poweroff()
    before=image_hash(disk)
    assert "Quota nodes=1/4 logical_blocks=1/2" in fsck(disk,compiler,"-Quota","/b")
    # IDs 2–4 hold the three directories, and inode 5 is /source/one.
    owners=fsck(disk,compiler,"-Inode","5")
    block=int(re.search(r"block=(\d+) logical=0 role=data",owners)[1])
    assert "extent_owners=2 shared=yes" in fsck(disk,compiler,"-Block",str(block))
    assert "region=journal" in fsck(disk,compiler,"-Block","1")
    assert image_hash(disk)==before
    corrupt=disk.with_name("corrupt.img")
    shutil.copyfile(disk,corrupt)
    with corrupt.open("r+b") as stream:
        stream.seek(470)
        first,=struct.unpack("<I",stream.read(4))
        stream.seek((first+block*8)*512)
        stream.write(b"corrupt")
    corrupt_hash=image_hash(corrupt)
    assert "first invalid extent owner inode=5" in fsck(corrupt,compiler,"-Block",str(block),success=False)
    assert image_hash(corrupt)==corrupt_hash
    with V7["boot_v7"](disk,logs / "reclaim.log") as g:
        g.boot(data_expected="/data: OurFS v7")
        g.expect("dataquota /data/b","Quota nodes=1/4 logical_blocks=1/2")
        g.expect("appshell","OurOS EL0 shell")
        g.expect("rm /data/source/n19 && echo done","^done$")
        g.expect("exit","App resources restored")
        g.expect("snapshotinfo /data/checkpoint", r"Snapshot extent blocks shared=40 exclusive=2")
        free_before = int(g.expect("snapshotinfo",r"pending_inode=0 staging_inode=0 free_blocks=(\d+)")[1])
        g.expect("snapshotdetach /data/checkpoint","Snapshot detached.")
        g.expect("snapshotinfo",r"pending_inode=[1-9]\d*")
        g.expect("snapshotreclaim","transactions=4 budget=4")
        g.expect("appshell","OurOS EL0 shell")
        g.expect("write /data/independent during-reclaim && sync && echo done","^done$")
        g.expect("exit","App resources restored")
        g.expect("snapshotinfo",r"pending_inode=[1-9]\d*")
        g.process.kill()
    with V7["boot_v7"](disk,logs / "recovered.log") as g:
        g.boot(data_expected="/data: OurFS v7")
        free_after = int(g.expect("snapshotinfo",r"pending_inode=0 staging_inode=0 free_blocks=(\d+)")[1])
        assert free_after >= free_before + 2, (free_before, free_after)
        g.expect("stat /data/checkpoint","fs: path not found")
        g.expect("cat /data/independent","^during-reclaim$")
        g.expect("datacheck","PASS: OurFS v7 inode reachability")
        g.expect("appshell","OurOS EL0 shell")
        g.expect("write /data/reused recovered && sync && echo done","^done$")
        g.expect("exit","App resources restored")
        g.poweroff()
    assert "Journal empty." in fsck(disk,compiler)
    print("PASS: independent quota and extent counts, immutable fsck inspection, four-transaction reclaim and reboot recovery.")


def sparse_disk(source, disk):
    blocks=5*1024**3//4096
    first=BOUNDARY//512-720
    sectors=blocks*8
    bitmap=42
    data=bitmap+(blocks+32767)//32768
    with source.open("rb") as src,disk.open("xb") as out:
        SPARSE(out)
        table=bytearray(src.read(512))
        boot_start,boot_size=struct.unpack_from("<II",table,454)
        struct.pack_into("<II",table,470,first,sectors)
        table[478:510]=bytes(32)
        out.write(table)
        remaining=(boot_start+boot_size-1)*512
        while remaining:
            chunk=src.read(min(remaining,1024*1024))
            if not chunk:
                raise ValueError("truncated boot partition")
            out.write(chunk)
            remaining-=len(chunk)
        for offset,value in (
            (0,struct.pack("<8s8Q",b"OUROSFV7",blocks,10,bitmap,data,32,8,57,15)),
            (10*4096,struct.pack("<QQ",2,1)),
            (bitmap*4096,((1<<data)-1).to_bytes((data+7)//8,"little")),
        ):
            out.seek(first*512+offset)
            out.write(value)
        out.truncate((first+sectors)*512)
    return first


def large(source, disk, compiler, logs):
    first=sparse_disk(source,disk)
    with V7["boot_v7"](disk,logs / "large-write.log",serial_socket=True) as g:
        V7["shell_v7"](g)
        # A full-size write buffer must work even with libc's guard bytes on.
        g.expect("export UOS_MALLOC_TRACE=1 && echo trace-ready", "^trace-ready$")
        marker = "PASS: bounded writes and a 128 MiB sparse file"
        g.send("run -t 100 /boot/FSCHK.ELF v7-stream")
        outcome = g.wait(r"^child exit=(\d+)$", 110)
        if outcome[1] != "0" or marker not in g.lines:
            g.expect("exit", "App resources restored")
            g.expect("storageinfo", r"^xHCI event_type=")
            raise RuntimeError(f"v7 stream failed. See {g.log}\n" + "\n".join(g.lines[-45:]))
        g.expect("unsetenv UOS_MALLOC_TRACE && echo trace-off", "^trace-off$")
        g.expect("mv /data/stream /data/high && echo done","^done$")
        g.expect("echo one >> /data/append && echo two >> /data/append && sync && echo done","^done$")
        g.expect("exit","App resources restored")
        g.expect("datascrub reset","Data scrub reset")
        g.expect("datascrub","(?i)scrub")
        g.poweroff()
    with V7["boot_v7"](disk,logs / "large-reopen.log",serial_socket=True) as g:
        g.boot(data_expected="/data: OurFS v7",enable_v7=False)
        g.expect("stat /data/high","bytes=134217728")
        g.expect("datacheck","PASS: OurFS v7 inode reachability")
        g.poweroff()
    ranges=fsck(disk,compiler,"-Inode","2")
    physical=[first*512+int(value)*4096 for value in re.findall(r"block=(\d+) logical=\d+ role=data",ranges)]
    assert min(physical)<BOUNDARY<=max(physical),(min(physical),max(physical))
    data,_=V7["read_file"](disk,"high")
    expected=hashlib.sha256()
    for i in range(1,33):
        expected.update(bytes([i])*65536)
    for _ in range(2048-33):
        expected.update(bytes(65536))
    expected.update(bytes(65532)+b"ta\0\0")
    assert hashlib.sha256(data).digest()==expected.digest()
    assert V7["read_file"](disk,"append")[0]==b"one\ntwo\n"
    print(f"PASS: 5 GiB v7 volume, 128 MiB file, physical data offsets {min(physical)}–{max(physical)}, SHA-256 {expected.hexdigest()}.")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image",type=Path)
    parser.add_argument("--host-compiler",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    parser.add_argument("--only",choices=("maintenance","large","workers"))
    args=parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        scratch=Path(tmp)
        if args.only in (None,"maintenance"):
            maintenance(args.image,scratch / "maintenance.img",args.host_compiler,args.output)
        if args.only in (None,"workers"):
            quota_workers(args.image,scratch / "workers.img",args.host_compiler,args.output)
        if args.only in (None,"large"):
            large(args.image,scratch / "large.img",args.host_compiler,args.output)


if __name__=="__main__":
    main()
