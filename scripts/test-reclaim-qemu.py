"""Reclaim cached file pages under memory pressure in QEMU (kernel plan task 534).

A 128 MiB guest boots with two 64 MiB OurFS v7 files built as in
scripts/test-page-cache-qemu.py; the page cache cannot hold both once free
memory reaches the high watermark. `PERF.ELF read` reads them alternately,
two passes each time, 32 passes in all (2 GiB), so the cache evicts its
own pages as it goes. Next, `PERF.ELF fill` maps and touches anonymous memory that is
only available after reclaim gives cached pages back. Free memory must
never fall below the min watermark, every pass must return the same
bytes, and no kernel stretch may exceed the warm latency budget in
docs/kernel-latency-budget.json while a warm fill reclaims.
"""

import argparse
import json
from pathlib import Path
import re
import runpy
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
CACHE = runpy.run_path(str(ROOT / "scripts/test-page-cache-qemu.py"))
Console = CACHE["Console"]
PASSES = 32


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def run(kernel, image, compiler, fill_mib):
    budget = json.loads((ROOT / "docs/kernel-latency-budget.json").read_text())["max_us"]
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = CACHE["build_image"](image, directory, compiler, files=2)
        with CACHE["boot"](kernel, disk, 128) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("datainit", "/data: OurFS v7", 180)
                # Two 64 MiB files, read alternately: together they do not fit.
                read_bytes = 0
                for i in range(PASSES // 2):
                    path = "/data/big64" if i % 2 == 0 else "/data/big64b"
                    warm = guest.check(f"appterm 300 /boot/PERF.ELF read {path}", "PERF {\"name\":\"read-warm\"", 310)
                    guest.wait("App resources restored", 60)
                    read_bytes += 2 * json.loads(re.search(r"PERF (\{.*\})", warm).group(1))["amount"]
                assert read_bytes == PASSES * 64 * 1024 * 1024, read_bytes
                cache = values(guest.check("fileinfo", "Page cache"))
                assert cache["evictions"] > 0 and cache["failures"] == 0, cache
                # The budget is for warm kernel paths (QEMU translates code the
                # first time it runs), so the first fill warms reclaim and the
                # cache is refilled before the measured fill.
                for measured in (False, True):
                    if measured:
                        guest.check("appterm 300 /boot/PERF.ELF read /data/big64", "PERF {\"name\":\"read-warm\"", 310)
                        guest.wait("App resources restored", 60)
                        guest.check("kernellatency reset", "Kernel latency counters reset.")
                    filled = guest.check(f"appterm 120 /boot/PERF.ELF fill {fill_mib}", "PERF {\"name\":\"fill\"",
                                         130)
                    guest.wait("App resources restored", 60)
                latency_line = guest.check("kernellatency", "Kernel latency v1")
                latency = values(latency_line)
                slowest = guest.wait("Kernel latency slowest source", 10).strip()
                guest.send("pageaudit")
                reclaim = values(guest.wait("Page reclaim", 20))
                after = values(guest.check("fileinfo", "Page cache"))
            finally:
                process.kill()
                process.wait()
    assert "\"name\":\"fill\"" in filled, filled
    assert reclaim["lowest_free"] >= reclaim["min"], reclaim
    assert reclaim["direct_pages"] + reclaim["background_pages"] > 0, reclaim
    assert after["reclaimed"] > 0 and after["pages"] < cache["pages"], (cache, after)
    assert latency["max_us"] <= budget, (latency_line.strip(), slowest, budget)
    print(f"PASS: a 128 MiB guest read two 64 MiB v7 files {PASSES} times in all (2 GiB) while the page cache held at most "
          f"{cache['pages']} pages and evicted {cache['evictions']}; mapping {fill_mib} MiB reclaimed "
          f"{after['reclaimed']} cached pages ({reclaim['direct_pages']} direct, {reclaim['background_pages']} "
          f"background). Free memory never fell below {reclaim['lowest_free']} pages (min watermark "
          f"{reclaim['min']}), and the longest kernel stretch was {latency['max_us']} us (budget {budget}).",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--fill-mib", type=int, default=48)
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.host_compiler.resolve(), options.fill_mib)
