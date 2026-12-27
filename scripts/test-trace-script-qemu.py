"""Ten one-line tracing scripts against known workloads (task 617).

Each script is compiled in the kernel to verified probe bytecode, attached
with `trace run`, and read with `trace show` after a workload whose result
is known: a fork storm makes 100 forks, SLEEP.ELF 25 sleeps 25 ms (bucket
21 at QEMU's 62.5 MHz counter), the periodic timer is INTID 30, and three
workers taking 1,024 jobs from one queue contend for its lock. A script
that does not compile is refused and leaves the active one in place.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
FORK, SLEEP, TIMER = 0x6F, 0xF, 30


def rows(lines):
    out = []
    for line in lines:
        match = re.match(r"TRACE key=(0x[0-9a-f]+)(?: (\S+))? count=(\d+)(?: sum=(\d+))?(?: hist(.*))?$", line)
        if match:
            hist = {int(b): int(n) for b, n in re.findall(r"b(\d+)=(\d+)", match[5] or "")}
            out.append({"key": int(match[1], 16), "symbol": match[2], "count": int(match[3]),
                        "sum": int(match[4] or 0), "hist": hist})
    return out


def show(guest):
    guest.send("trace show")
    lines = [guest.wait("TRACE script=", 20)]
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        try:
            line = guest.wait("", max(0.2, deadline - time.monotonic()))
        except RuntimeError:
            break
        if not line.startswith("TRACE key="):
            break
        lines.append(line)
    return lines


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive",
            f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
            "-device", "usb-storage,bus=xhci.0,drive=m"]
    workloads = {
        "fork": ["appterm 60 /boot/FORKCHK.ELF storm"],
        "sleep": ["appterm 10 /boot/SLEEP.ELF 25"],
        "heap": ["appterm 10 /boot/HEAPDEMO.ELF"],
        "queue": ["smpqueue 256", "smpwait"] * 4,
    }
    scripts = [
        ("syscall count by code", "fork"),
        ("syscall hist elapsed", "sleep"),
        ("syscall if code == 15 hist elapsed", "sleep"),
        ("syscall sum elapsed by code", "sleep"),
        ("irq count by code", "sleep"),
        ("fault count by cpu", "heap"),
        ("switch count by value", "fork"),
        ("syscall count by caller", "sleep"),
        ("lock sum elapsed by code", "queue"),
        ("lock hist elapsed", "queue"),
    ]
    results = {}
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            for script, workload in scripts:
                if workload == "queue" and "smp" not in results:
                    guest.check("smpstart", "Secondary CPUs online=3", 60)
                    results["smp"] = True
                guest.check(f"trace run {script}", "verified instructions", 10)
                for command in workloads[workload]:
                    if command.startswith("app"):
                        guest.send(command)
                        guest.wait("App resources restored", 120)
                    elif command == "smpwait":
                        guest.check(command, "PASS: SMP queue verified jobs=256", 30)
                    else:
                        guest.check(command, "Secondary queue submitted", 10)
                    time.sleep(0.5)
                results[script] = show(guest)
                time.sleep(0.3)
            refused = guest.check("trace run syscall count by pid", "Trace script", 10)
            kept = show(guest)
            guest.check("trace off", "Tracing script detached", 10)
            guest.check("echo still-working", "still-working", 20)
        finally:
            process.kill()
            process.wait()
    r = {script: rows(lines) for script, lines in results.items() if script != "smp"}
    by_key = lambda script: {row["key"]: row for row in r[script]}
    assert by_key("syscall count by code").get(FORK, {}).get("count", 0) >= 100, results["syscall count by code"]
    hist = r["syscall hist elapsed"][0]
    assert sum(hist["hist"].values()) == hist["count"] and any(b in hist["hist"] for b in (21, 22)), hist
    one = r["syscall if code == 15 hist elapsed"]
    assert len(one) == 1 and one[0]["count"] == 1 and set(one[0]["hist"]) <= {21, 22}, one
    assert r["syscall sum elapsed by code"][0]["key"] == SLEEP, r["syscall sum elapsed by code"]
    assert r["irq count by code"][0]["key"] == TIMER and r["irq count by code"][0]["count"] >= 10, r["irq count by code"]
    assert sum(row["count"] for row in r["fault count by cpu"]) >= 1, r["fault count by cpu"]
    assert max(row["count"] for row in r["switch count by value"]) >= 100, r["switch count by value"]
    caller = r["syscall count by caller"]
    assert caller and all(row["symbol"] and "+" in row["symbol"] for row in caller), caller
    locks = r["lock sum elapsed by code"]
    assert locks and locks[0]["count"] >= 50 and locks[0]["sum"] > 0, locks
    waits = r["lock hist elapsed"][0]
    assert waits["count"] >= 50 and sum(waits["hist"].values()) == waits["count"], waits
    assert "rejected" in refused and 'script="lock hist elapsed"' in kept[0], (refused, kept)
    print(f"PASS: ten tracing scripts gave the expected results: {by_key('syscall count by code')[FORK]['count']} "
          f"forks, a 25 ms sleep in bucket {min(one[0]['hist'])}, {r['irq count by code'][0]['count']} timer "
          f"interrupts, call sites named ({caller[0]['symbol']}), and {locks[0]['count']} contended waits on the "
          f"queue lock; a bad script was refused and the active one kept.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    args = parser.parse_args()
    run(args.kernel.resolve(), args.image.resolve())


if __name__ == "__main__":
    main()
