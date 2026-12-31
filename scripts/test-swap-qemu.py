"""Run a 768 MiB anonymous working set in a 256 MiB QEMU guest (kernel plan task 535).

The fixture image gets a 700 MiB large-index OurFS v7 /data partition and
five 128 MiB swap files (`swapon /data/swapN 128`). `PERF.ELF swap 768`
maps 768 MiB of anonymous memory, writes every page with words derived
from its index, then reads every page back and checks every word, so
most pages go to swap and come back. Swap pages are sealed with
AES-128-GCM under a per-boot key and checked on every read. The test
requires every page to verify, no swap error, batched disk writes, and
that `swapoff` returns every page and removes the files, so the same
names can be used again.
"""

import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
AREAS, AREA_MIB = 5, 128


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def enable_area(guest, index, virtio_storage):
    command = f"swapon /data/swap{index} {AREA_MIB}"
    guest.send(command)
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        line = guest.wait("", max(0, deadline - time.monotonic()))
        if line == "Disk swap enabled.":
            return
        if line.startswith("swapon "):
            if virtio_storage:
                guest.send("storageinfo")
                guest.wait("VirtIO block queue submitted=")
                # The report ends before the next monitor prompt. Read the
                # request history so the failing opcode and result survive.
                guest.send("swapinfo")
                guest.wait("Swap RAM used=")
            raise RuntimeError(f"{command!r} failed: {line}\n" + "\n".join(guest.recent))
    raise RuntimeError(f"{command!r} did not complete:\n" + "\n".join(guest.recent))


def boot(kernel, disk, virtio_storage=False):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
            "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false", "-device",
            "virtio-rng-device", "-drive", f"file={disk},if=none,format=raw,id=media"]
    if virtio_storage:
        args.extend(["-device", "virtio-blk-device,drive=media"])
    else:
        args.extend(["-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"])
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def run(kernel, image, mib, virtio_storage=False):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "swap.img"
        subprocess.run([sys.executable, str(ROOT / "scripts/mkfs-v7.py"), str(image), str(disk), "--data-mib",
                        str(AREAS * AREA_MIB + 60), "--large-index"], check=True, stdout=subprocess.DEVNULL)
        with boot(kernel, disk, virtio_storage) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("datainit", "/data: OurFS v7", 180)
                guest.check("datawrite on", "/data")
                for i in range(AREAS):
                    enable_area(guest, i, virtio_storage)
                if virtio_storage:
                    queue_before = values(guest.check("storageinfo", "VirtIO block queue submitted="))
                start = time.monotonic()
                write = guest.check(f"appterm 3600 /boot/PERF.ELF swap {mib}", "PERF {\"name\":\"swap-write\"", 3600)
                verify = guest.wait("PERF {\"name\":\"swap-verify\"", 3600)
                ended = guest.wait("App resources restored", 300)
                elapsed = time.monotonic() - start
                swap = values(guest.check("swapinfo", "Swap RAM used="))
                if virtio_storage:
                    queue_after = values(guest.check("storageinfo", "VirtIO block queue submitted="))
                    assert queue_after["submitted"] == queue_after["completed"] > queue_before["submitted"]
                    assert queue_after["flushes"] > queue_before["flushes"], (queue_before, queue_after)
                    print(f"PASS: swap completed {queue_after['submitted'] - queue_before['submitted']} queued requests.")
                guest.check("swapoff", "Disk swap disabled.", 600)
                after = values(guest.check("swapinfo", "Swap RAM used="))
                # swapoff removed the files: the same names work again.
                enable_area(guest, 0, virtio_storage)
                guest.check("swapoff", "Disk swap disabled.", 120)
            finally:
                process.kill()
                process.wait()
    for line in (write, verify):
        record = json.loads(re.search(r"PERF (\{.*\})", line).group(1))
        assert record["amount"] == mib << 20, record
    assert "FAIL" not in ended, ended
    assert swap["errors"] == 0 and swap["disk_out"] >= (mib - 256) * 256 and swap["disk_in"] > 0, swap
    assert swap["runs"] > 0 and after["disk_used"] == 0 and after["disk_areas"] == 0, (swap, after)
    if not virtio_storage:
        DIAG["record_metric"]("swap.working_set_s", elapsed, "s", "lower")  # task 621
    print(f"PASS: a 256 MiB guest ran a {mib} MiB anonymous working set in {elapsed:.0f} s with every page "
          f"verified: {swap['disk_out']} pages swapped out ({swap['runs']} batched writes) and {swap['disk_in']} "
          "read back through AES-GCM checks, no swap error; swapoff returned every page and removed the files.",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--mib", type=int, default=768)
    parser.add_argument("--virtio-storage", action="store_true")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.mib, options.virtio_storage)
