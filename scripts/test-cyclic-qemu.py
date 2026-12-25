"""Budget timer wakeup latency under CPU and memory load (kernel plan task 546).

`PERF.ELF timer 1000 load` starts a CPU spinner and a memory churner (map,
touch and unmap 4 MiB in a loop), then sleeps 1 ms a thousand times and
reports how late each wakeup was. The p99 and maximum must stay within
docs/timer-latency-budget.json. Like the kernel latency budget, these
budgets may only go down.
"""

import argparse
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
BUDGET = ROOT / "docs/timer-latency-budget.json"


def run(kernel, image, measure_only):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "cyclic.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("proclimits 4 3", "Process capacity: foreground=4")
                guest.send("appterm 120 /boot/PERF.ELF timer 1000 load")
                lines = [guest.wait(f"PERF {{\"name\":\"{name}\"", 60) for name in ("timer-p50", "timer-p99",
                                                                                     "timer-max")]
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    measured = {re.search(r"\"name\":\"timer-(\w+)\"", line)[1]: int(re.search(r"\"us\":(\d+)", line)[1])
                for line in lines}
    if measure_only:
        print(json.dumps(measured))
        return
    budget = json.loads(BUDGET.read_text(encoding="utf-8"))
    assert measured["p99"] <= budget["p99_us"], (measured, budget)
    assert measured["max"] <= budget["max_us"], (measured, budget)
    for key in ("p50", "p99", "max"):  # task 621
        DIAG["record_metric"](f"timer.wakeup_{key}_us", measured[key], "us", "lower")
    print(f"PASS: under CPU and memory load, 1 ms sleeps woke p50={measured['p50']} us p99={measured['p99']} us "
          f"max={measured['max']} us late (budget p99 {budget['p99_us']} us, max {budget['max_us']} us).", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--measure", action="store_true", help="print the measurement without checking the budget")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.measure)
