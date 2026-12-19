"""Pure timing qualification policy for the mixed I/O workload."""

BUDGET_US = {"p50": 25000, "p95": 50000, "p99": 75000}
DIAGNOSTIC_ALLOWANCE_US = 25000
HOSTED_IDLE_REFERENCE_US = 15000

def latency_budget(baseline, hosted):
    # Four virtual CPUs on a four-CPU hosted Windows runner compete with
    # QEMU's I/O threads and the host. Calibrate a bounded multiplier using
    # the independent idle measurement, before examining the loaded samples.
    idle_median = baseline["latency_us"]["p50"]
    if not hosted:
        return dict(BUDGET_US)
    # Scale the reference by the observed idle service time, bounded at
    # 1.5x independently of the loaded measurements.
    numerator = min(3 * HOSTED_IDLE_REFERENCE_US // 2,
                    max(HOSTED_IDLE_REFERENCE_US, idle_median))
    return {name: limit * numerator // HOSTED_IDLE_REFERENCE_US
            for name, limit in BUDGET_US.items()}


def over_budget(report, baseline, budget=None):
    budget = BUDGET_US if budget is None else budget
    latency=report["latency_us"]
    baseline_latency=baseline["latency_us"]
    report["idle_delta_us"]={name:value-baseline_latency[name] for name,value in latency.items()}
    # Retain slow observations relative to idle, including runs that meet the
    # fixed latency budget. The threshold is independent of the fastest run.
    diagnostic=min(BUDGET_US["p95"],baseline_latency["p95"]+DIAGNOSTIC_ALLOWANCE_US)
    report["stall_threshold_us"]=diagnostic
    stalls=[]
    for i,(start,end) in enumerate(report["intervals_us"],1):
        if end-start<=diagnostic:
            continue
        phases=set()
        for entered,touched,synced,echoed in report["worker_spans_us"]:
            for name,left,right in (("memory-touch",entered,touched),("writeback",touched,synced),
                                    ("network",synced,echoed)):
                if left<end and right>start:
                    phases.add(name)
        stalls.append({"sample":i,"us":end-start,"overlapping_phases":sorted(phases),
                       "classification":"concurrent work" if phases else "no measured worker overlap"})
    report["stalls"]=stalls
    return [key for key,limit in budget.items() if latency[key]>limit]

