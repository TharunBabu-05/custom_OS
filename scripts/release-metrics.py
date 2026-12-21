"""Compare release I/O profiles offline and optionally gate comparable medians."""
import argparse
import json
import math
import statistics
from pathlib import Path


TARGETS = ("aarch64", "riscv64", "x86_64")


def load(directory, target):
    if directory is None:
        return None
    matches = list(directory.glob(f"**/{target}/io-baseline.json"))
    if len(matches) > 1:
        raise ValueError(f"duplicate {target} benchmark reports")
    if matches:
        profile = json.loads(matches[0].read_text(encoding="utf-8"))
        if profile["target"] != target:
            raise ValueError(f"benchmark target mismatch for {target}")
        return profile
    return None


def workloads(profile):
    if profile is None:
        return {}
    return {**profile["metrics"], "tls-handshake": profile["tls_handshake"]}


def workload_key(profile, metric):
    return (profile["environment"], profile["qemu"], profile["cpus"], profile.get("benchmark_version", 1),
            metric.get("operations"), metric.get("bytes"), metric.get("clock", "guest monotonic"),
            metric.get("managed_bytes"), len(metric.get("samples_us", [])), len(metric.get("samples_bytes", [])))


def samples(metric, unit):
    values = metric.get("samples_"+unit.removeprefix("median_"), [])
    if not values or any(type(v) not in (int, float) or not math.isfinite(v) or v <= 0 for v in values):
        raise ValueError("Invalid benchmark samples")
    if type(metric.get(unit)) not in (int, float) or statistics.median(values) != metric[unit]:
        raise ValueError("Benchmark median does not match samples")
    return values


def compare(candidate, baseline, limit, tail_limit=None):
    rows = []
    for target in TARGETS:
        current, previous = load(candidate, target), load(baseline, target)
        current_metrics, previous_metrics = workloads(current), workloads(previous)
        for name in sorted(set(current_metrics) | set(previous_metrics) or {"all workloads"}):
            new, old = current_metrics.get(name, {}), previous_metrics.get(name, {})
            row = {"target": target, "workload": name,
                   "scope": "common" if name in ("v7-read", "scheduler-child-roundtrip") else "target-specific",
                   "candidate": new, "baseline": old,
                   "candidate_profile": {key: value for key, value in (current or {}).items()
                                         if key in ("revision", "inputs_sha256", "qemu", "cpus", "benchmark_version", "environment")},
                   "baseline_profile": {key: value for key, value in (previous or {}).items()
                                        if key in ("revision", "inputs_sha256", "qemu", "cpus", "benchmark_version", "environment")}}
            unit = next((key for key in ("median_us", "median_bytes") if key in new), None)
            if unit is None:
                row["status"] = new.get("status", "candidate missing")
            elif unit not in old:
                row["status"] = old.get("status", "baseline missing") if baseline else "recorded"
            elif (not current.get("environment") or not previous.get("environment") or
                  workload_key(current, new) != workload_key(previous, old)):
                row["status"] = "incompatible configuration or workload"
            else:
                now, before = new[unit], old[unit]
                if not all(math.isfinite(value) and value > 0 for value in (now, before)):
                    raise ValueError(f"{target} {name} has an invalid median")
                row["change_percent"] = round((now/before - 1)*100, 2)
                row["status"] = "regression" if limit is not None and now > before*(1+limit/100) else "compared"
                if unit == "median_us" and tail_limit is not None:
                    new_samples, old_samples = samples(new, unit), samples(old, unit)
                    peak, prior_peak = max(new_samples), max(old_samples)
                    row["worst_sample_change_percent"] = round((peak/prior_peak-1)*100, 2)
                    if peak > prior_peak*(1+tail_limit/100):
                        row["status"] = "regression"
            rows.append(row)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("report", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--max-slowdown-percent", type=float)
    parser.add_argument("--max-worst-sample-slowdown-percent", type=float)
    args = parser.parse_args()
    tail_limit = args.max_worst_sample_slowdown_percent
    if tail_limit is not None and (not args.baseline or not math.isfinite(tail_limit) or tail_limit < 0):
        parser.error("a worst-sample threshold requires a baseline and a finite nonnegative value")
    if args.max_slowdown_percent is not None and (
            not args.baseline or not math.isfinite(args.max_slowdown_percent) or args.max_slowdown_percent < 0):
        parser.error("a slowdown threshold requires a baseline and a finite nonnegative value")
    try:
        rows = compare(args.candidate, args.baseline, args.max_slowdown_percent, tail_limit)
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(rows, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"Benchmark comparison: {error}\n")
    print(f"Benchmark comparison: {args.report}")
    if any(row["status"] == "regression" for row in rows) or (tail_limit is not None and any(
            row["status"] in ("candidate missing", "baseline missing", "incompatible configuration or workload")
            for row in rows)):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
