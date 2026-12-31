"""Exercise both opt-in persistent root profiles through reboots."""
import argparse
from pathlib import Path
import runpy
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
format_v7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]


def trim(source, qemu, kernel, logs, work):
    disk = Path(work) / "trim.img"
    format_v7(source, disk, 32, path_cow=True, large_index=True,
              sentinel=(b"trim-live", b"retained"))
    with Guest(qemu, kernel, disk, 0, logs / "trim.log", virtio_storage=True) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("maint trim 60", "Built-in maintenance scheduled.")
        for _ in range(25):
            state = guest.expect("maint status", r"trim runs=(\d+) failures=(\d+) discarded_blocks=(\d+)")
            if int(state.group(1)):
                assert state.group(2) == "0" and int(state.group(3)), state.group()
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("Background trim did not complete")
        guest.expect("maint off", "Built-in maintenance schedules cleared.")
        guest.expect("cat /data/trim-live", r"^retained$")
        guest.expect("cat /proc/storage", r"discard_requests=[1-9]\d* discard_sectors=[1-9]\d* discard_errors=0")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.poweroff()
    print("PASS: scheduled VirtIO discard preserved live data.")


def direct_root(source, qemu, kernel, logs, work):
    disk = Path(work) / "direct-root.img"
    first, _ = format_v7(source, disk, 32, path_cow=True, large_index=True)
    options = dict(append="ouros.startup=monitor ouros.root=v7", virtio_storage=True)
    with Guest(qemu, kernel, disk, 0, logs / "v7-first.log", **options) as guest:
        guest.wait("Root mounted: OurFS v7 at /.", 60)
        guest.expect("cat /proc/mounts", r"^data / ouros rw,version=7,")
        guest.wait(r"^tmpfs /tmp tmpfs rw,version=0,max_file_bytes=1048576,")
        guest.expect("cat /etc/hostname", r"^ouros$")
        guest.send("write /var/log/persist.txt durable-root")
        guest.expect("cat /var/log/persist.txt", r"^durable-root$")
        guest.expect("irqinit", "GICv2 initialization: ok")
        guest.expect("timerstart", "Periodic physical timer started")
        guest.expect("appshell", "OurOS EL0 shell")
        guest.expect("ls /", r"^d tmp/$")
        guest.app("cat /boot/SHELL.ELF > /tmp/large.elf")
        guest.expect("cmp /boot/SHELL.ELF /tmp/large.elf && echo tmpfs-verified", r"^tmpfs-verified$")
        guest.send("exit")
        guest.wait("App resources restored")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.poweroff()
    with Guest(qemu, kernel, disk, 0, logs / "v7-second.log", **options) as guest:
        guest.wait("Root mounted: OurFS v7 at /.", 60)
        guest.expect("cat /var/log/persist.txt", r"^durable-root$")
        guest.expect("stat /tmp/large.elf", "fs: path not found")
        guest.poweroff()
    with disk.open("r+b") as stream:
        stream.seek(first * 512)
        stream.write(bytes(512))
    with Guest(qemu, kernel, disk, 0, logs / "v7-fallback.log", **options) as guest:
        guest.wait(r"root: OurFS v7 check failed \(.+\); using RAM root", 60)
        guest.expect("cat /proc/mounts", r"^ramfs / ramfs rw,")
        guest.expect("cat /etc/hostname", r"^ouros$")
        guest.expect("stat /var/log/persist.txt", "fs: path not found")
        guest.poweroff()
    print("PASS: direct V7 root, multi-page volatile files, reboot persistence and corrupt-superblock fallback.",
          flush=True)


def compression_policy(source, qemu, kernel, logs, work):
    disk = Path(work) / "compression.img"
    format_v7(source, disk, 32, path_cow=True, large_index=True, compressed=True)
    payload = "compression-policy-" + "x" * 64
    with Guest(qemu, kernel, disk, 0, logs / "compression.log", virtio_storage=True) as guest:
        guest.boot(data_expected="/data: OurFS v7", enable_v7=True)
        guest.send("mkdir /data/raw")
        guest.expect("datacompress /data/raw off", "Compression policy: off")
        guest.send(f"write /data/raw/plain {payload}")
        guest.expect("datacompress /data/raw/plain", "Compression policy: off")
        guest.send(f"write /data/packed {payload}")
        guest.expect("datacompress /data/packed", "Compression policy: on")
        guest.expect("appshell", "OurOS EL0 shell")
        result = guest.expect("sha256 /data/packed", r"^([0-9a-f]{64})  /data/packed$")
        guest.expect("sha256 /data/raw/plain", rf"^{result[1]}  /data/raw/plain$")
        guest.expect("exit", "App resources restored")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.poweroff()
    with Guest(qemu, kernel, disk, 0, logs / "compression-reopen.log", virtio_storage=True) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("datacompress /data/raw/plain", "Compression policy: off")
        guest.expect("datacompress /data/packed", "Compression policy: on")
        guest.expect("cat /data/packed", f"^{payload}$")
        guest.expect("cat /data/raw/plain", f"^{payload}$")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.poweroff()
    print("PASS: inherited per-file compression policy and identical decoded data after reboot.")


def run(source):
    logs = ROOT / "build/handoff-test/root-overlay"
    logs.mkdir(parents=True, exist_ok=True)
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    kernel = ROOT / "build/handoff-test/kernel.bin"
    profile = "ouros.startup=monitor ouros.root=data-overlay"
    with tempfile.TemporaryDirectory(dir=logs) as work:
        disk = Path(work) / "root.img"
        format_v7(source, disk, 32, path_cow=True, large_index=True)
        with Guest(qemu, kernel, disk, 0, logs / "first.log", append=profile) as guest:
            guest.wait("Root overlay active: OurFS v7 over RAMFS.", 60)
            guest.expect("cat /etc/hostname", r"^ouros$")
            guest.expect("irqinit", "GICv2 initialization: ok")
            guest.expect("timerstart", "Periodic physical timer started")
            guest.expect("maint scrub 30 10", "Built-in maintenance scheduled.")
            for attempt in range(25):
                state = guest.expect("maint status", r"^Maintenance scrub runs=(\d+) failures=0")
                if int(state.group(1)):
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError("Background checksum scrub did not complete")
            guest.expect("maint off", "Built-in maintenance schedules cleared.")
            guest.send("write /etc/persist.txt configuration")
            guest.expect("cat /etc/persist.txt", r"^configuration$")
            guest.send("write /home/user/note.txt retained")
            guest.expect("cat /home/user/note.txt", r"^retained$")
            guest.send("write /tmp/volatile.txt scratch")
            guest.expect("cat /tmp/volatile.txt", r"^scratch$")
            guest.expect("cat /proc/storage", r"^mount=/data read_sectors=[1-9]\d* write_sectors=[1-9]\d* syncs=[1-9]\d*")
            guest.poweroff()
        with Guest(qemu, kernel, disk, 0, logs / "second.log", append=profile) as guest:
            guest.wait("Root overlay active: OurFS v7 over RAMFS.", 60)
            guest.expect("cat /etc//persist.txt", r"^configuration$")
            guest.expect("cat /home/user/note.txt", r"^retained$")
            guest.expect("stat /tmp/volatile.txt", "fs: path not found")
            guest.send("write /data/root/.ouros-root damaged")
            guest.expect("cat /data/root/.ouros-root", r"^damaged$")
            guest.poweroff()
        with Guest(qemu, kernel, disk, 0, logs / "fallback.log", append=profile) as guest:
            guest.wait("Root overlay unavailable. Using volatile RAMFS.", 60)
            guest.expect("cat /etc/hostname", r"^ouros$")
            guest.expect("stat /etc/persist.txt", "fs: path not found")
            guest.expect("cat /data/root/etc/persist.txt", r"^configuration$")
            guest.poweroff()
        trim(source, qemu, kernel, logs, work)
        direct_root(source, qemu, kernel, logs, work)
        compression_policy(source, qemu, kernel, logs, work)
    print("PASS: persistent root, volatile /tmp, and corrupt-marker fallback.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    run(parser.parse_args().image.resolve(strict=True))
