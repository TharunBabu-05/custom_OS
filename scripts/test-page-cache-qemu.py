"""Measure a 64 MiB sequential read from OurFS v7 in QEMU (kernel plan task 533).

The fixture image gets a 96 MiB /data partition, and the host transfer
tool (scripts/v7-file-transfer.c) formats it as a fresh large-index OurFS
v7 volume holding a 64 MiB file with known contents. The handoff-test kernel then runs
`PERF.ELF read /data/big64`, which reads the file twice in 512-byte calls
and reports the cold and the warm pass. Both passes must return the same
bytes. --record writes the timings to build/page-cache/<label>.json;
--require-speedup BASELINE.json fails unless the warm pass is at least
--factor times faster than the recorded baseline's warm pass.
--warm-factor N, which needs no baseline from the same machine, fails
unless the warm pass is N times faster than the cold pass of the same run:
without a page cache both passes read v7 from storage and take as long.
"""

import argparse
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
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
FILE_BYTES = 64 * 1024 * 1024
CHUNK = 4096


def contents(offset, file=0):
    """Deterministic, incompressible-enough file bytes for one chunk."""
    return hashlib.shake_256(offset.to_bytes(8, "little") + bytes([file])).digest(CHUNK)


def build_image(image, directory, compiler, files=1):
    """Files are /big64, then /big64b, /big64c ... of FILE_BYTES each."""
    disk = Path(directory) / "page-cache.img"
    subprocess.run([sys.executable, str(ROOT / "scripts/mkfs-v7.py"), str(image), str(disk), "--data-mib",
                    str(32 + 64 * files), "--large-index"], check=True, stdout=subprocess.DEVNULL)
    helper = Path(directory) / "v7-file-transfer.exe"
    subprocess.run([str(compiler), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude",
                    "scripts/v7-file-transfer.c", "filesystem/ourfs_v7.c", "drivers/storage/block.c", "lib/sha256.c",
                    "lib/compress.c", "-o", str(helper)], cwd=ROOT, check=True)
    with disk.open("rb") as raw:
        size = raw.seek(0, 2)
        raw.seek(0)
        first, sectors = FORMAT["data_partition"](raw.read(512), size // 512)
    # restore formats a fresh large-index volume, then expects the root first.
    lines = [f"D {0o755} 0 0 0 {b'/'.hex()}\n"]
    # Binary pipe: a text pipe on Windows would end each line with CR LF.
    with subprocess.Popen([str(helper), "restore", str(disk), str(first), str(sectors)],
                          stdin=subprocess.PIPE) as process:
        process.stdin.write("".join(lines).encode())
        for file in range(files):
            name = ("/big64" + ("" if not file else chr(ord("a") + file))).encode()
            process.stdin.write(f"F {0o644} 0 0 {FILE_BYTES} {name.hex()}\n".encode())
            digest = hashlib.sha256()
            for offset in range(0, FILE_BYTES, CHUNK):
                data = contents(offset, file)
                digest.update(data)
                process.stdin.write(f"B {offset} {data.hex()}\n".encode())
            process.stdin.write(f"H {digest.hexdigest()}\n".encode())
        process.stdin.close()
        assert process.wait() == 0, "v7 import failed"
    return disk


def boot(kernel, disk, memory):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
            "-m", str(memory), "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio",
            "-kernel", str(kernel), "-append", "ouros.startup=monitor", "-drive",
            f"file={disk},if=none,format=raw,id=media", "-device", "qemu-xhci,id=xhci,p3=0", "-device",
            "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def measure(kernel, disk, memory):
    with boot(kernel, disk, memory) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready")
            time.sleep(0.3)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("storageinit", "/boot: FAT32")
            guest.check("datainit", "/data: OurFS v7", 180)
            cold = guest.check("appterm 300 /boot/PERF.ELF read /data/big64", "PERF {\"name\":\"read-cold\"", 310)
            warm = guest.wait("PERF {\"name\":\"read-warm\"", 310)
            guest.wait("App resources restored", 60)
            cache = [guest.check("fileinfo", "Page cache").strip()]
        finally:
            process.kill()
            process.wait()
    passes = {}
    for line in (cold, warm):
        record = json.loads(re.search(r"PERF (\{.*\})", line).group(1))
        assert record["amount"] == FILE_BYTES, record
        passes[record["name"]] = {"us": record["us"], "kib_s": round(FILE_BYTES / 1024 / (record["us"] / 1e6))}
    return passes, cache


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--memory", type=int, default=512, help="guest RAM in MiB")
    parser.add_argument("--record", help="label to save the timings under build/page-cache")
    parser.add_argument("--require-speedup", type=Path, help="baseline JSON from an earlier --record")
    parser.add_argument("--factor", type=float, default=2.0)
    parser.add_argument("--warm-factor", type=float)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = build_image(options.image.resolve(), directory, options.host_compiler.resolve())
        passes, cache = measure(options.kernel.resolve(), disk, options.memory)
    print(json.dumps(passes), *cache, sep="\n")
    metric = DIAG["record_metric"]  # task 621
    metric("page_cache.read_cold_kib_s", passes["read-cold"]["kib_s"], "KiB/s", "higher")
    metric("page_cache.read_warm_kib_s", passes["read-warm"]["kib_s"], "KiB/s", "higher")
    metric("page_cache.warm_over_cold", passes["read-cold"]["us"] / passes["read-warm"]["us"], "x", "higher")
    if options.record:
        output = ROOT / "build/page-cache"
        output.mkdir(parents=True, exist_ok=True)
        (output / f"{options.record}.json").write_text(json.dumps(passes, indent=2) + "\n")
    if options.warm_factor:
        ratio = passes["read-cold"]["us"] / passes["read-warm"]["us"]
        assert ratio >= options.warm_factor, (passes, cache, ratio)
        print(f"PASS: 64 MiB sequential v7 read: the warm pass ({passes['read-warm']['kib_s']} KiB/s) was "
              f"{ratio:.1f}x the cold pass ({passes['read-cold']['kib_s']} KiB/s); {cache[0] if cache else ''}",
              flush=True)
    if options.require_speedup:
        baseline = json.loads(options.require_speedup.read_text())
        ratio = baseline["read-warm"]["us"] / passes["read-warm"]["us"]
        assert ratio >= options.factor, (baseline, passes, ratio)
        print(f"PASS: 64 MiB sequential v7 read: cold {passes['read-cold']['kib_s']} KiB/s, warm "
              f"{passes['read-warm']['kib_s']} KiB/s, {ratio:.1f}x the baseline warm pass "
              f"({baseline['read-warm']['kib_s']} KiB/s); both passes returned the same bytes.", flush=True)


if __name__ == "__main__":
    main()
