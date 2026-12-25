"""Check the tickless idle monitor and report timer wakeup latency (kernel plan task 543).

With UART receive interrupts on (`uartirq on`), an idle monitor stops its
periodic tick. It sleeps in WFI until console input, a process deadline or
at most one second passes. Over five idle seconds the boot CPU must take
fewer than 10 timer interrupts per second (the periodic tick is 100 Hz).
Console input typed during the idle must arrive intact. `PERF.ELF timer 1000`
then sleeps 1 ms a thousand times and reports the wakeup latency at p50,
p99 and the maximum.
"""

import argparse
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
IDLE_SECONDS = 5


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def run(kernel, image, smp):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "tickless.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp",
                str(smp), "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio",
                "-kernel", str(kernel), "-append", "ouros.startup=monitor", "-drive",
                f"file={disk},if=none,format=raw,id=m", "-device", "qemu-xhci,id=xhci,p3=0", "-device",
                "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("uartirq on", "UART RX IRQ buffering on.")
                guest.check("deadlineinfo", "Active deadlines")
                before = values(guest.wait("Tickless idles=", 10))
                time.sleep(IDLE_SECONDS)
                guest.check("echo tickless-input-intact-0123456789", "tickless-input-intact-0123456789")
                guest.check("deadlineinfo", "Active deadlines")
                after = values(guest.wait("Tickless idles=", 10))
                perf = []
                guest.send("appterm 60 /boot/PERF.ELF timer 1000")
                for name in ("timer-p50", "timer-p99", "timer-max"):
                    perf.append(guest.wait(f"PERF {{\"name\":\"{name}\"", 40))
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    seconds = (after["uptime_ms"] - before["uptime_ms"]) / 1000
    interrupts = after["timer_interrupts"] - before["timer_interrupts"]
    rate = interrupts / seconds
    assert after["idles"] > before["idles"], (before, after)
    assert rate < 10, f"{interrupts} timer interrupts in {seconds:.1f} s"
    latency = {re.search(r"\"name\":\"(timer-\w+)\"", line)[1]: int(re.search(r"\"us\":(\d+)", line)[1])
               for line in perf}
    print(f"PASS: idle monitor took {rate:.1f} timer interrupts/s over {seconds:.1f} s (periodic tick 100/s); "
          f"1 ms sleep wakeup latency p50={latency['timer-p50']} us p99={latency['timer-p99']} us "
          f"max={latency['timer-max']} us.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--smp", type=int, default=1)
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.smp)
