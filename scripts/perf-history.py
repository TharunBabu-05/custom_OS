"""Track performance results per commit and fail on a regression (task 621).

The QEMU suites append results through record_metric() in
scripts/test-qemu-diagnostics.py, one JSON line per metric, to the files in
--metrics. `check` compares each result with the median of the same metric
over the last 10 commits in --history (JSON lines, newest last), prints the
before and after numbers, appends this commit's record and writes the
history back. A gated metric that is more than --tolerance percent worse
than its median fails the run. Gated metrics are ratios measured within one
run, which do not depend on how fast the runner is; raw times vary on
shared runners and are tracked and reported, but do not fail a run.

    python scripts/perf-history.py check --metrics build/ci-metrics \\
        --history build/perf-history/history.jsonl --commit SHA --run RUN_ID
"""

import argparse
import json
from pathlib import Path
import statistics
import sys
import time

WINDOW = 10
KEEP = 200


def load_metrics(directory):
    metrics = {}
    for path in sorted(Path(directory).rglob("*.jsonl")):
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.strip():
                record = json.loads(line)
                metrics[record["name"]] = record
    return metrics


def load_history(path):
    if not path.exists():
        return []
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]


def compare(metrics, history, tolerance):
    rows, regressions = [], []
    for name, record in sorted(metrics.items()):
        previous = [h["metrics"][name] for h in history[-WINDOW:] if name in h.get("metrics", {})]
        value = record["value"]
        if len(previous) < 3:
            rows.append((name, record, None, None, "new" if not previous else f"{len(previous)} samples"))
            continue
        median = statistics.median(previous)
        change = 0.0 if not median else (value - median) / median * 100
        worse = change > tolerance if record["better"] == "lower" else change < -tolerance
        status = "REGRESSION" if worse and record["gate"] else "slower (tracked)" if worse else "ok"
        rows.append((name, record, median, change, status))
        if worse and record["gate"]:
            regressions.append((name, record, median, change))
    return rows, regressions


def check(args):
    metrics = load_metrics(args.metrics)
    history_path = Path(args.history)
    history = load_history(history_path)
    rows, regressions = compare(metrics, history, args.tolerance)
    print(f"Performance history: {len(metrics)} metrics, {len(history)} earlier commits, window {WINDOW}, "
          f"tolerance {args.tolerance}%.")
    for name, record, median, change, status in rows:
        before = "-" if median is None else f"{median:g}"
        delta = "" if change is None else f" ({change:+.1f}%)"
        gate = "gated" if record["gate"] else "tracked"
        print(f"  {name}: {before} -> {record['value']:g} {record['unit']}{delta}, {record['better']} is better, "
              f"{gate}: {status}")
    if metrics:
        history.append({"commit": args.commit, "run": args.run, "time": int(time.time()),
                        "metrics": {name: record["value"] for name, record in metrics.items()}})
        history_path.parent.mkdir(parents=True, exist_ok=True)
        history_path.write_text("".join(json.dumps(h) + "\n" for h in history[-KEEP:]), encoding="utf-8")
    if regressions:
        for name, record, median, change in regressions:
            print(f"FAIL: {name} regressed {change:+.1f}% against the median of the last {WINDOW} commits: "
                  f"{median:g} -> {record['value']:g} {record['unit']}.")
        return 1
    print("PASS: no gated metric regressed by more than the tolerance.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    run = commands.add_parser("check")
    run.add_argument("--metrics", required=True)
    run.add_argument("--history", required=True)
    run.add_argument("--commit", required=True)
    run.add_argument("--run", default="local")
    run.add_argument("--tolerance", type=float, default=5.0)
    sys.exit(check(parser.parse_args()))


if __name__ == "__main__":
    main()
