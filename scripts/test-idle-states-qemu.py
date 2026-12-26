"""Idle CPUs choose WFI or PSCI CPU_SUSPEND by predicted idle length (task 584).

Four CPUs boot to the monitor with the secondary CPUs routed and console
input on its interrupt, so every CPU can sleep. Two `cpuidle` snapshots
10 s apart measure residency per CPU and state: over that idle window the
guest must spend at least 90 % of its online time in the deepest state
(CPU_SUSPEND), and each worker as well. A multicore FPCHK run must then
pass, and the governor must have used WFI too (the first idle period of a
CPU has no history, and short idles stay shallow). Timer wakeup latency is
checked against docs/timer-latency-budget.json by test-cyclic-qemu.py on
the same kernel.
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
WINDOW = 10
DEEPEST = 0.90


def snapshot(guest):
    guest.send("cpuidle")
    rows = {}
    for cpu in range(4):
        line = guest.wait(f"CPU {cpu} online", 20)
        rows[cpu] = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
    return rows


def run(kernel, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor"]
    if image:
        args += ["-drive", f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
                 "-device", "usb-storage,bus=xhci.0,drive=m"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            if image:
                guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("smpstart", "Secondary CPUs online=3", 60)
            guest.check("smpirq on", "Secondary SGI routes ready", 30)
            guest.check("uartirq on", "UART RX", 20)
            time.sleep(2)
            first = snapshot(guest)
            time.sleep(WINDOW)
            second = snapshot(guest)
            if image:
                guest.send("appmulti -t 30 -n 4 /boot/FPCHK.ELF")
                guest.wait("Multicore EL0 workers=", 120)
                guest.wait("App resources restored", 60)
            after = snapshot(guest)
        finally:
            process.kill()
            process.wait()
    states = ("active_us", "wfi_us", "wfe_us", "suspend_us")
    delta = {cpu: {key: second[cpu][key] - first[cpu][key] for key in states} for cpu in range(4)}
    share = {cpu: delta[cpu]["suspend_us"] / max(1, sum(delta[cpu].values())) for cpu in range(4)}
    total = sum(delta[cpu]["suspend_us"] for cpu in range(4)) / max(1, sum(sum(d.values()) for d in delta.values()))
    assert total >= DEEPEST, (total, delta)
    assert all(share[cpu] >= DEEPEST for cpu in range(1, 4)), (share, delta)
    assert all(after[cpu]["suspend_entries"] > first[cpu]["suspend_entries"] for cpu in range(4)), (first, after)
    assert all(after[cpu]["wfi_entries"] >= 1 for cpu in range(4)), after
    print(f"PASS: over {WINDOW} s an idle four-CPU guest spent {total:.1%} of its online time in CPU_SUSPEND "
          f"(per CPU {', '.join(f'{share[cpu]:.1%}' for cpu in range(4))}); every CPU also used WFI"
          f"{' and a multicore FPCHK run passed' if image else ''}.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path, nargs="?", help="boot image for the multicore FPCHK run")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve() if options.image else None)
