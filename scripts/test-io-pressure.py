"""Verify broker cancellation, worker parking, pin budgets and mixed-load latency."""

import argparse
import json
import math
import os
from pathlib import Path
import platform
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
PERF = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
PRESSURE = (r"VM pressure v1 resident=(\d+) shared=(\d+) pinned=(\d+) dirty=(\d+) swapped=(\d+) "
            r"low=(\d+) high=(\d+) pressure_events=(\d+) evictions=(\d+)")
SAMPLES = 24
BUDGET = {"p50": 25, "p95": 35, "p99": 50}
FLOOR_US = 5000


def counters(guest):
    return tuple(map(int, guest.expect("vmpressure", PRESSURE).groups()))


def thresholds(guest):
    free = int(guest.expect("meminfo", r"free_pages=(\d+)")[1])
    guest.expect(f"vmpressure {free + 128} {free + 136}", PRESSURE)


def smp(guest):
    guest.expect("smpstart", "Secondary CPUs online=3")
    guest.expect("smpirq on", "Secondary SGI routes ready")


def checks(qemu, kernel, disk, output):
    with RELEASE["ReleaseGuest"](qemu, kernel, disk, 0, output / "io-pressure.log", smp=4) as guest:
        guest.boot(data_expected="/data: OurFS v7")
        smp(guest)
        initial = counters(guest)
        oom = guest.expect("oominfo", r"OOM requests=\d+ victims=\d+ unresolved=\d+")[0]
        guest.expect("iopark 100", "I/O park remaining=100 completed=0 failed=0")
        guest.expect("appsmpshell", "OurOS EL0 shell")
        guest.app("run -t 100 /boot/PERF.ELF io-drain", r"PASS: 100 queued pipe/socket", timeout=115)
        guest.app("run /boot/PERF.ELF io-pin-quota", "PASS: nested group rejected pin charge")
        guest.app("run /boot/PERF.ELF io-pin-exit", "PASS: active mappings resisted unmap")
        guest.expect("exit", "App resources restored")
        guest.expect("iopark", "I/O park remaining=0 completed=100 failed=0")
        thresholds(guest)
        guest.expect("appsmpshell", "OurOS EL0 shell")
        guest.app("run /boot/PERF.ELF vm-pressure", "PASS: 48 anonymous pages")
        guest.expect("exit", "App resources restored")
        final = counters(guest)
        if initial[:5] != final[:5] or final[7] <= initial[7] or final[8] <= initial[8]:
            raise RuntimeError(f"VM accounting or reclaim mismatch: {initial} -> {final}")
        guest.expect("oominfo", re.escape(oom))
        guest.expect("fileinfo", "Open files: 0/16")
        guest.expect("datacheck", r"PASS: OurFS v7 inode reachability")
        guest.poweroff()
    print("PASS: 100 worker park cycles with queued I/O, pin limits, and pre-OOM reclaim.")


def mixed(qemu, kernel, disk, output):
    with RELEASE["ReleaseGuest"](qemu, kernel, disk, 0, output / "mixed-load.log", smp=4) as guest:
        guest.boot(data_expected="/data: OurFS v7", net=True)
        smp(guest)
        thresholds(guest)
        before = counters(guest)
        guest.expect("appsmpshell", "OurOS EL0 shell")
        samples = []
        with PERF["tcp_echo"](expected=None) as port:
            guest.send(f"run -t 60 /boot/PERF.ELF mixed-load 10.0.2.2 {port}")
            for index in range(1, SAMPLES + 1):
                sample = guest.wait(r'PERF (\{"name":"mixed-shell".*\})|^child exit=\d+$', 25)
                if not sample[1]:
                    raise RuntimeError(f"Mixed command exited after {len(samples)} measurements: {sample[0]}")
                record = json.loads(sample[1])
                if record["amount"] != index or record["us"] <= 0:
                    raise RuntimeError(f"Invalid mixed shell sample: {record}")
                samples.append(record["us"])
            totals = guest.wait(r"^MIXED totals rounds=(\d+) synced=(\d+) tcp_bytes=(\d+) page_touches=(\d+)$")
            guest.wait(r"^child exit=0$")
        guest.send("exit")
        dispatches = guest.wait(r"Run queues .* dispatches=(\d+)/(\d+)/(\d+)/(\d+)")
        guest.wait("App resources restored")
        after = counters(guest)
        if before[:5] != after[:5] or after[8] <= before[8]:
            raise RuntimeError("Mixed workload did not reclaim and restore its mappings")
        guest.poweroff()
    rounds, storage, tcp, pages = map(int, totals.groups())
    cpu = list(map(int, dispatches.groups()))
    if rounds < 2 or storage != rounds or tcp != rounds * 512 or pages != rounds * 48 or not any(cpu[1:]):
        raise RuntimeError("Incomplete mixed workload")
    ordered = sorted(samples)
    return {
        "latency_us": {key: ordered[math.ceil(len(ordered) * int(key[1:]) / 100) - 1] for key in BUDGET},
        "samples_us": samples,
        "operations": {"shell": len(samples), "storage_syncs": storage, "tcp_bytes": tcp,
                       "page_touches": pages, "evictions": after[8] - before[8]},
        "cpu_dispatches": cpu,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/io-pressure")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--only", choices=("checks", "mixed"))
    args = parser.parse_args()
    if args.baseline and args.only == "checks":
        parser.error("--baseline requires a mixed workload")
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    args.output.mkdir(parents=True, exist_ok=True)
    kernel = args.kernel.resolve(strict=True)
    source = args.source.resolve(strict=True)
    with tempfile.TemporaryDirectory(dir=args.output) as raw:
        if args.only != "mixed":
            disk = Path(raw) / "checks.img"
            FORMAT(source, disk, 64)
            checks(qemu, kernel, disk, args.output)
        if args.only == "checks":
            return
        disk = Path(raw) / "mixed.img"
        FORMAT(source, disk, 64)
        measurements = mixed(qemu, kernel, disk, args.output)
    environment = {
        "workload": 1, "shell_samples": SAMPLES, "platform": platform.platform(),
        "machine": platform.machine(), "cpu": os.environ.get("PROCESSOR_IDENTIFIER", platform.processor()),
        "host_cpus": os.cpu_count(),
        "guest": "virt-9.2/cortex-a76/TCG/4 CPUs", "qemu_sha256": PERF["digest"](qemu),
    }
    report = {"environment": environment, "budget_percent": BUDGET, "noise_floor_us": FLOOR_US,
              "kernel_sha256": PERF["digest"](kernel), "source_sha256": PERF["digest"](source), **measurements}
    result = args.output / "mixed-load.json"
    result.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if args.baseline:
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
        if baseline["environment"] != environment:
            raise ValueError("Mixed-load baseline environment differs")
        for name, percent in BUDGET.items():
            prior = baseline["latency_us"][name]
            if prior <= 0:
                raise ValueError(f"Invalid mixed-load baseline for {name}")
            limit = prior + max(FLOOR_US, prior * percent / 100)
            if measurements["latency_us"][name] > limit:
                raise RuntimeError(f"Mixed-load {name} exceeds {limit:.0f} us. See {result}")
    print(f"PASS: mixed-load latency {measurements['latency_us']}; report {result}")


if __name__ == "__main__":
    main()
