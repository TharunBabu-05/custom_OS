"""Record block-queue throughput on USB and verify queued VirtIO/NVMe storage.

`blkqbench` reads 256 single sectors from the mounted /boot device in random
and in sequential order, directly with block_read and through the block
request queue (elevator order, deadline dispatch, read merging). The
sequential queued run must merge reads into batches and finish faster than
the direct sequential run. The file workload measures a 4 MiB sequential
transfer and 64 random 4 KiB accesses, verifies interrupt/FUA counters and
checks both volumes after an abrupt stop. A marked spare NVMe image runs the
same file pattern through direct polling and queued interrupt completion.
"""

import argparse
import hashlib
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
WORK = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
Guest = WORK["Guest"]


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "blockq.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                line = guest.check("blkqbench", "reads=256", 120)
            finally:
                process.kill()
                process.wait()
    assert line.startswith("Block queue"), line
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
    assert fields["sequential_merged"] > 0, line
    assert fields["sequential_queued_us"] < fields["sequential_direct_us"], line
    print(f"PASS: {line.strip()}", flush=True)


def benchmark_payload():
    expected = bytearray(b"".join(bytes([page % 251]) * 4096 for page in range(1024)))
    for i in range(64):
        page = (i * 73 + 19) % 1024
        expected[page * 4096:(page + 1) * 4096] = bytes([255 - i]) * 4096
    return expected


def file_bench(kernel, image, output, baseline=False):
    output.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256(benchmark_payload()).hexdigest()
    with tempfile.TemporaryDirectory(dir=output) as directory:
        disk, nvme = (Path(directory) / name for name in ("virtio.img", "nvme.img"))
        WORK["format_v7"](image, disk, 32, data_mib=32, path_cow=True)
        shutil.copyfile(image, nvme)
        def guest(name):
            return Guest(DIAG["QEMU"], kernel, disk, 0, output / f"{name}.log",
                         virtio_storage=True, nvme_disk=nvme, serial_socket=True)
        with guest("write") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("appterm 300 /boot/FSCHK.ELF v7-queue", r"Block file bench .*", 320)
            timings = next(line for line in g.lines if line.startswith("Block file bench "))
            g.wait(r"cleanup=restored", 20)
            g.wait(r"^process=0 path=/boot/FSCHK.ELF state=exited code=0 ")
            g.wait("App resources restored")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability", 120)
            if not baseline:
                line = g.expect("storageinfo", r"^VirtIO block queue submitted=.*").group()
                counts = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
                assert counts["submitted"] == counts["completed"] > 0, counts
                assert counts["fua_writes"] > 0 and counts["flushes"] >= counts["fua_writes"], counts
                assert counts["irq_completions"] > 0, counts
                print(f"PASS: {line}", flush=True)
            g.expect("removable mount rw", "Secondary FAT32 mounted")
            g.send("write /removable/QUEUE.TXT durable")
            g.wait(r"^> write /removable/QUEUE.TXT durable$")
            g.expect_command("cat /removable/QUEUE.TXT", r"^durable$")
            if not baseline:
                g.send("removable info")
                line = g.wait(r"^NVMe block queue submitted=.*").group()
                counts = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
                assert counts["submitted"] == counts["completed"] > 0 and counts["flushes"] > 0, counts
                assert counts["irq_completions"] > 0, counts
                print(f"PASS: {line}", flush=True)
            g.expect("removable eject", "Secondary volume flushed and detached")
            # The application synced before this abrupt stop.
            g.process.kill()
        with guest("reopen") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.expect("appshell", "OurOS EL0 shell")
            g.expect(f"sha256 /data/queue-bench", rf"^{digest}  /data/queue-bench$", 120)
            g.expect("exit", "App resources restored")
            g.expect("removable mount", "Secondary FAT32 mounted")
            g.expect("cat /removable/QUEUE.TXT", r"^durable$")
            g.expect("removable eject", "Secondary volume flushed and detached")
            g.poweroff()
    print(f"PASS: {'baseline' if baseline else 'queued'} {timings}, hashes verified after power cut.", flush=True)


def nvme_bench(kernel, image, output):
    output.mkdir(parents=True, exist_ok=True)
    inspect = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))["read_file"]
    expected = benchmark_payload()
    with tempfile.TemporaryDirectory(dir=output) as directory:
        work = Path(directory)
        primary = work / "boot.img"
        shutil.copyfile(image, primary)
        raw = work / "format-source.img"
        signature = b"OUROS-NVME-BENCH-V1\0"
        mbr = bytearray(512)
        mbr[:len(signature)] = signature
        struct.pack_into("<B3xII", mbr, 466, 0xDA, 2048, 32 * 2048)
        mbr[510:] = b"\x55\xaa"
        with raw.open("wb") as disk:
            disk.write(mbr)
            disk.truncate((2048 + 32 * 2048) * 512)
        for direct in (True, False):
            mode = "direct" if direct else "queued"
            spare = work / f"{mode}.img"
            WORK["format_v7"](raw, spare, 32, (b"bench-fixture", signature), path_cow=True, large_index=True)
            with Guest(DIAG["QEMU"], kernel, primary, 0, output / f"{mode}.log", virtio_storage=True,
                       nvme_disk=spare, serial_socket=True) as g:
                g.wait("Kernel monitor ready", 60)
                g.expect("irqinit", "GICv2 initialization: ok")
                g.expect("timerstart", "Periodic physical timer started")
                command = "nvmebench direct" if direct else "nvmebench"
                line = g.expect(command, rf"^(?:NVMe v7 bench {mode} .*|NVMe benchmark .*failed.*)$", 150).group()
                assert line.startswith(f"NVMe v7 bench {mode} "), line
                counts = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
                assert all(counts[key] > 0 for key in ("seq_write_us", "seq_read_us", "random_write_us", "random_read_us")), line
                assert (counts["irq_completions"] > 0) == (not direct), line
                g.process.kill()
            assert inspect(spare, "queue-bench")[0] == expected, f"wrong durable file in {mode} NVMe run"
            print(f"PASS: {line}, file verified offline after stop.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--baseline-kernel", type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "build/block-queue-qemu")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--file-only", action="store_true")
    mode.add_argument("--nvme-only", action="store_true")
    options = parser.parse_args()
    if options.baseline_kernel:
        file_bench(options.baseline_kernel.resolve(), options.image.resolve(), options.output / "baseline", True)
    if not (options.file_only or options.nvme_only):
        run(options.kernel.resolve(), options.image.resolve())
    if not options.nvme_only:
        file_bench(options.kernel.resolve(), options.image.resolve(), options.output / "queued")
    if not options.file_only:
        nvme_bench(options.kernel.resolve(), options.image.resolve(), options.output / "nvme")
