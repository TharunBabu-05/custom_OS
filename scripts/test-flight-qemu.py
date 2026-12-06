"""Check trace JSON and verified syscall and network probes in a four-CPU guest."""

import argparse
import json
from pathlib import Path
import runpy
import struct
import tempfile


ROOT = Path(__file__).resolve().parents[1]
perf = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))
OUT = perf["OUT"]


def fixtures(folder):
    folder.mkdir(parents=True, exist_ok=True)
    # Count UOS_SYS_TIME_US (104) by incrementing counter two three times.
    code = [(2, 0, 0, 0, 0), (8, 0, 0, 0, 104), (9, 0, 0, 0, 6),
            (1, 1, 0, 0, 1), (11, 0, 1, 0, 2), (10, 0, 0, 2, 4),
            (0, 0, 0, 0, 0)]
    (folder / "QTESTVM.BIN").write_bytes(b"".join(struct.pack("<BBBBI", *row) for row in code))
    bad = [(5, 0, 0, 0, 0), (0, 0, 0, 0, 0)]  # Uses undefined registers.
    (folder / "QTESTBAD.BIN").write_bytes(b"".join(struct.pack("<BBBBI", *row) for row in bad))


def counters(guest, hook):
    line = guest.check(f"probe {hook}", f"Probe {hook} attached counters=")
    return [int(value) for value in line.split("counters=", 1)[1].split(",")]


def export(guest, path):
    guest.check("trace stop", "Trace stopped")
    guest.check("trace dump", "TRACE JSON BEGIN")
    lines = []
    while True:
        line = guest.wait("", 30)
        if line == "TRACE JSON END":
            break
        lines.append(line)
    report = json.loads("\n".join(lines))
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def run(image, kernel, qemu, output):
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="flight-", dir=OUT) as staging:
        disk = Path(staging) / "flight.qcow2"
        with perf["guest_machine"](qemu, kernel, image, disk, cpus=4) as (guest, _):
            perf["network"](guest)
            guest.check("probe rx default", "Probe attached")
            guest.check("probe syscall default", "Probe attached")
            guest.check("smpstart", "Secondary CPUs online=3")
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.check("trace start", "Trace recording")
            guest.check("appmulti -t 1 -n 4 /boot/SPIN.ELF", "App resources restored", 20)
            guest.check("appterm 2 /boot/FAULT.ELF", "App resources restored")
            guest.check("qnet ping 10.0.2.2", "virtio-net ping queued")
            summary = guest.check("flightview", "Flight live calls=")
            values = dict(field.split("=") for field in summary.split() if "=" in field)
            assert int(values["calls"]) > 0 and int(values["EL0_preemptions"]) > 0, summary
            alloc = guest.wait("Heap/slab alloc=")
            assert int(alloc.split("alloc=")[1].split()[0]) > 0
            assert int(alloc.split("PMM buddy pages alloc=")[1].split()[0]) > 0
            guest.wait("SYSCALL COUNT MEAN_US MAX_US")
            assert sum(counters(guest, "syscall")) > 0
            rx = counters(guest, "rx")
            assert rx[0] > 0 and rx[1] >= 14 * rx[0], rx
            report = export(guest, output)
            events = report["traceEvents"]
            kinds = {row["name"] for row in events}
            assert kinds >= {"syscall", "irq", "switch", "page-fault", "network-rx"}, kinds
            assert {row["tid"] for row in events if row["name"] == "switch"} == {0, 1, 2, 3}
            assert report["counter_hz"] > 0 and all(row["ts"] >= 0 for row in events)
            guest.check("smpirq off", "Secondary SGI routes released")
            guest.check("smpstop", "Secondary CPU stacks released")
            guest.check("trace start", "Trace recording")
            guest.check("preempttest", "PASS: timer preemption preserved EL1 registers", 35)
            kernel_trace = export(guest, output.with_stem(output.stem + "-kernel"))
            assert any(row["name"] == "kernel-switch" for row in kernel_trace["traceEvents"])
            assert "EL1_preemptions=0" not in guest.check("flightview", "Flight stopped calls=")
            guest.check("probe syscall load /boot/QTESTVM.BIN", "Probe attached")
            guest.check("probe syscall load /boot/QTESTBAD.BIN", "Probe rejected. Active program retained")
            guest.check("trace start", "Trace recording")
            guest.check("appterm 45 /boot/PERF.ELF", "App resources restored", 55)
            result = counters(guest, "syscall")
            assert result[2] >= 3 and result[2] % 3 == 0 and sum(result) == result[2], result
            wrapped = export(guest, output.with_stem(output.stem + "-wrapped"))
            assert wrapped["overwritten"] > 0 and len(wrapped["traceEvents"]) == 256
            guest.check("probe syscall off", "Probe detached")
            guest.check("probe rx off", "Probe detached")
    print("PASS: all trace event classes, four CPU lanes, overwrite accounting, probe bounds and live counters.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--fixtures", type=Path)
    mode.add_argument("--image", type=Path)
    parser.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=perf["QEMU"])
    parser.add_argument("--output", type=Path, default=OUT / "flight-trace.json")
    args = parser.parse_args()
    if args.fixtures:
        fixtures(args.fixtures)
    else:
        run(args.image.resolve(strict=True), args.kernel.resolve(strict=True),
            args.qemu.resolve(strict=True), args.output.resolve())
