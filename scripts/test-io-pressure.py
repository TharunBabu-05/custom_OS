"""Verify broker cancellation, worker parking, pin budgets and mixed-load latency."""

import argparse
from contextlib import nullcontext
import json
import math
from pathlib import Path
import re
import runpy
import tempfile
from benchmark_profile import profile, restrict_cpus
from io_pressure_budget import BUDGET_US, latency_budget, over_budget

ROOT = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
PERF = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
PRESSURE = (r"VM pressure v1 resident=(\d+) shared=(\d+) pinned=(\d+) dirty=(\d+) swapped=(\d+) "
            r"low=(\d+) high=(\d+) pressure_events=(\d+) evictions=(\d+)")
SAMPLES = 128
# Four CPUs: workers cpu1-cpu3. The kernel lists every worker slot (task 619);
# the slots this guest does not have must stay at zero.
COMPLETION = r"VirtIO worker batches {} cpu1=(\d+) cpu2=(\d+) cpu3=(\d+)(?: cpu[4-9]=0)* boot=(\d+)"
STORAGE_WRITE = (r"^Storage writes queued=(\d+) completed=(\d+) cancelled=(\d+) overlap=(\d+) pending=(\d+) "
                 r"max_dispatch_us=(\d+)$")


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
        guest.app("run /boot/PERF.ELF group-backing", "PASS: group VM backing")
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


def completion_counts(guest):
    guest.send("smpio")
    return {kind: list(map(int, guest.wait(COMPLETION.format(kind)).groups()))
            for kind in ("block","network")}


def mixed(qemu, kernel, disk, log, *, idle=False, parked=False, require_storage_queue=False):
    with RELEASE["ReleaseGuest"](qemu, kernel, disk, 0, log, smp=4, virtio_storage=True) as guest:
        environment = profile(guest.command, (Path(__file__), ROOT / "scripts/io_pressure_budget.py",
                                              ROOT / "user/applications/perf.c"))
        environment["shell_samples"] = SAMPLES
        guest.boot(data_expected="/data: OurFS v7", net=True)
        smp(guest)
        thresholds(guest)
        if parked:
            guest.expect("smppark 0x1", "Secondary CPUs parked=1")
        guest.expect("trace start", "Trace recording")
        before = counters(guest)
        previous = completion_counts(guest)
        if require_storage_queue:
            guest.wait(r"^VirtIO block completions during storage rounds=0$")
            guest.expect("waitinfo", r"^Storage writes queued=0 completed=0 cancelled=0 overlap=0 pending=0 ")
        guest.expect("appsmpshell", "OurOS EL0 shell")
        samples,intervals,spans = [],[],[]
        worker_metrics = {}
        rounds = storage = tcp = pages = reclaimed = 0
        fixture=nullcontext(None) if idle else PERF["tcp_echo"](expected=None)
        with fixture as port:
            mode = "mixed-idle" if idle else f"mixed-load 10.0.2.2 {port}"
            guest.send(f"run -t 90 /boot/PERF.ELF {mode}")
            for index in range(1, SAMPLES + 1):
                sample = guest.wait(r"^MIXED shell (\d+) (\d+) (\d+)$|^child exit=\d+$", 25)
                if not sample[1]:
                    raise RuntimeError(f"Mixed command exited after {len(samples)} measurements: {sample[0]}")
                ordinal,start,end=map(int,sample.groups())
                if ordinal!=index or end<=start:
                    raise RuntimeError(f"Invalid mixed shell sample: {sample[0]}")
                intervals.append((start,end))
                samples.append(end-start)
            if not idle:
                totals = guest.wait(r"^MIXED totals rounds=(\d+) synced=(\d+) tcp_bytes=(\d+) page_touches=(\d+) reclaimed=(\d+)$")
                rounds,storage,tcp,pages,reclaimed=map(int,totals.groups())
                spans=[tuple(map(int,row.split()[2:])) for row in guest.lines if row.startswith("MIXED span ")]
                admission = next((row for row in guest.lines if row.startswith("MIXED admission_us=")), "")
                writeback = next((row for row in guest.lines if row.startswith("MIXED writeback ")), "")
                fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", writeback)}
                if not re.fullmatch(r"MIXED admission_us=\d+", admission) or set(fields) != {
                        "peak", "limit", "wait_us", "sync_us", "peak_pages"}:
                    raise RuntimeError("Missing or malformed worker queue timings")
                worker_metrics = {"admission_us": int(admission.split("=")[1]), "writeback": fields}
                if len(spans) != min(rounds, 128) or not spans or any(
                        len(span) != 4 or list(span) != sorted(span) for span in spans):
                    raise RuntimeError("Invalid worker phase timings")
                for index, name in enumerate(("page_touch", "storage_sync", "tcp_echo")):
                    durations = sorted(span[index+1]-span[index] for span in spans)
                    worker_metrics[name + "_us"] = {key: durations[math.ceil(len(durations)*int(key[1:])/100)-1]
                                                    for key in BUDGET_US}
            guest.wait(r"^child exit=0$")
        guest.send("exit")
        dispatches = guest.wait(r"Run queues .* dispatches=(\d+)/(\d+)/(\d+)/(\d+)")
        guest.wait("App resources restored")
        after = counters(guest)
        if before[:5] != after[:5] or (not idle and after[8] <= before[8]):
            raise RuntimeError("Mixed workload did not reclaim and restore its mappings")
        completed={kind: [value-old for value,old in zip(row,previous[kind])]
                   for kind,row in completion_counts(guest).items()}
        if require_storage_queue:
            boot_completions = int(guest.wait(r"^VirtIO block completions during storage rounds=(\d+)$")[1])
            queued, finished, cancelled, overlap, pending, dispatch_us = map(
                int, guest.expect("waitinfo", STORAGE_WRITE).groups())
            if queued != storage or finished != storage or cancelled or pending or bool(overlap) != bool(storage):
                raise RuntimeError(f"Incomplete deferred storage: writes={storage}, queued={queued}, completed={finished}, "
                                   f"cancelled={cancelled}, overlap={overlap}, pending={pending}")
            if bool(boot_completions) != bool(storage):
                raise RuntimeError(f"Expected storage lane completions for {storage} writes, observed {boot_completions}")
            worker_metrics["storage_lane"] = {"queued": queued, "completed": finished, "overlap": overlap,
                                              "boot_completions": boot_completions, "max_dispatch_us": dispatch_us}
        if parked:
            guest.expect("smpstart 0x1", "Secondary CPUs online=3")
        guest.expect("trace stop","Trace stopped")
        guest.send("trace dump")
        guest.wait("TRACE JSON END",60)
        guest.poweroff()
    cpu = list(map(int, dispatches.groups()))
    if not idle and (rounds < 2 or storage != rounds or tcp != rounds * 512 or pages != rounds * 49 or not any(cpu[1:])):
        raise RuntimeError("Incomplete mixed workload")
    if not idle:
        for kind,counts in completed.items():
            workers=counts[:3]
            eligible=workers[1:] if parked else workers
            if min(eligible)<=0 or max(eligible)-min(eligible)>1 or counts[3] or (parked and workers[0]):
                raise RuntimeError(f"Unbalanced {kind} completions (parked={parked}): {counts}")
    ordered = sorted(samples)
    return {
        "environment": environment,
        "latency_us": {key: ordered[math.ceil(len(ordered) * int(key[1:]) / 100) - 1] for key in BUDGET_US},
        "samples_us": samples,
        "intervals_us": intervals,
        "worker_spans_us": spans,
        "worker_metrics": worker_metrics,
        "operations": {"shell": len(samples), "storage_syncs": storage, "tcp_bytes": tcp,
                       "page_touches": pages, "evictions": after[8] - before[8],"group_reclaimed":reclaimed},
        "cpu_dispatches": cpu,
        "completion_batches": completed,
    }



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/io-pressure")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--host-cpus", type=int, help="Limit this runner and QEMU children to a fixed host CPU count")
    parser.add_argument("--only", choices=("checks", "mixed"))
    parser.add_argument("--hosted-tcg", action="store_true", help="Apply bounded idle calibration for shared hosted Windows TCG")
    parser.add_argument("--require-storage-queue", action="store_true", help="Verify the broker defers v7 writes")
    args = parser.parse_args()
    if args.host_cpus is not None:
        restrict_cpus(args.host_cpus)
    if args.baseline and args.only == "checks":
        parser.error("--baseline requires a mixed workload")
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    args.output.mkdir(parents=True, exist_ok=True)
    if args.only != "checks" and (args.output / "mixed-load.json").exists():
        parser.error("Choose a fresh --output directory to preserve existing measurements")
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
        idle_disk=Path(raw)/"idle.img"
        FORMAT(source,idle_disk,64)
        lane = {"require_storage_queue": args.require_storage_queue}
        baseline_idle=mixed(qemu,kernel,idle_disk,args.output/"idle-load.log",idle=True, **lane)
        measurements = mixed(qemu, kernel, disk, args.output/"mixed-load.log", **lane)
        # A shared four-CPU runner occasionally stalls one loaded measurement
        # past the budget (p95 55 ms where 11 ms is typical). The budget does
        # not move: a miss is measured once more on a fresh disk, and the
        # run fails only if both measurements miss.
        first_attempt = None
        if over_budget(dict(measurements), baseline_idle, latency_budget(baseline_idle, args.hosted_tcg)):
            first_attempt = measurements["latency_us"]
            retry_disk = Path(raw) / "mixed-retry.img"
            FORMAT(source, retry_disk, 64)
            measurements = mixed(qemu, kernel, retry_disk, args.output/"mixed-load-retry.log", **lane)
        parked_disk=Path(raw)/"parked.img"
        FORMAT(source,parked_disk,64)
        parked=mixed(qemu,kernel,parked_disk,args.output/"parked-load.log",parked=True, **lane)
    environment = measurements["environment"]
    budget = latency_budget(baseline_idle, args.hosted_tcg)
    report = {"budget_us":budget, "reference_budget_us": BUDGET_US,
              "timing_profile": "hosted-tcg" if args.hosted_tcg else "reference",
              "reference_ceiling_exceeded": [name for name, limit in BUDGET_US.items()
                                             if measurements["latency_us"][name] > limit],
              "kernel_sha256": PERF["digest"](kernel), "source_sha256": PERF["digest"](source),
              "idle":baseline_idle,"parked":parked,"first_attempt_latency_us":first_attempt,**measurements}
    if baseline_idle["environment"]!=environment:
        raise RuntimeError("Idle and loaded environments differ")
    failures=over_budget(report,baseline_idle,budget)
    # Parking intentionally changes CPU capacity. Retain the same latency
    # diagnostics while qualifying this case on eligible completion lanes.
    parked["latency_ceiling_exceeded"]=over_budget(parked,baseline_idle,budget)
    result = args.output / "mixed-load.json"
    if args.baseline:
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
        if baseline["environment"] != environment or baseline.get("timing_profile", "reference") != report["timing_profile"]:
            raise ValueError("Mixed-load baseline environment differs")
        if baseline.get("source_sha256") != report["source_sha256"]:
            raise ValueError("Mixed-load baseline disk fixture differs")
        report["prior_loaded_delta_us"]={}
        for name,value in measurements["latency_us"].items():
            prior=baseline["latency_us"][name]
            if prior<=0:
                raise ValueError(f"Invalid mixed-load baseline for {name}")
            report["prior_loaded_delta_us"][name]=value-prior
        if "worker_metrics" in baseline:
            previous = baseline["worker_metrics"]
            current = measurements["worker_metrics"]
            report["prior_worker_delta_us"] = {
                phase: {key: value - previous[phase][key] for key, value in current[phase].items()}
                for phase in ("page_touch_us", "storage_sync_us", "tcp_echo_us")
            }
            report["prior_worker_delta_us"]["writeback"] = {
                key: current["writeback"][key] - previous["writeback"][key] for key in ("wait_us", "sync_us")
            }
    result.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if failures:
        raise RuntimeError(f"Mixed-load latency exceeded the fixed budget: {failures}. "
                           f"Loaded={measurements['latency_us']}, idle={baseline_idle['latency_us']}, "
                           f"limits={budget}, host CPUs={environment['available_host_cpus']}. See {result}")
    retried = f" (remeasured after {first_attempt})" if first_attempt else ""
    print(f"PASS: {report['timing_profile']} mixed-load latency {measurements['latency_us']}{retried}; "
          f"limits={budget}, reference exceeded={report['reference_ceiling_exceeded']}; report {result}")


if __name__ == "__main__":
    main()
