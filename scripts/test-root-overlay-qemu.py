"""Exercise the opt-in persistent root profile through reboots."""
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
    print("PASS: persistent root, volatile /tmp, and corrupt-marker fallback.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    run(parser.parse_args().image.resolve(strict=True))
