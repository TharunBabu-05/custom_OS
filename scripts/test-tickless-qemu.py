"""Check tick suppression for the idle monitor and a lone EL0 task.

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


def worker_timer(guest):
    return values(guest.check("smptimer", "Secondary CPU 0x0000000000000001 timer=local"))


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
                if smp > 1:
                    guest.check("smpstart", f"Secondary CPUs online={smp - 1}", 60)
                    guest.check("smpirq on", "Secondary SGI routes ready")
                guest.check("uartirq on", "UART RX IRQ buffering on.")
                guest.check("deadlineinfo", "Active deadlines")
                before = values(guest.wait("Tickless idles=", 10))
                time.sleep(IDLE_SECONDS)
                guest.check("echo tickless-input-intact-0123456789", "tickless-input-intact-0123456789")
                guest.check("deadlineinfo", "Active deadlines")
                after = values(guest.wait("Tickless idles=", 10))
                guest.check("appterm 5 /boot/SPIN.ELF", "EL0 timeout test: infinite user loop.")
                spin = values(guest.wait("EL0 timing:", 15))
                guest.wait("App resources restored", 15)
                guest.check("appterm 10 /boot/SPIN.ELF", "EL0 timeout test: infinite user loop.")
                # Let the broker finish handling the initial console write.
                time.sleep(0.1)
                process.stdin.write(b"\x03")
                process.stdin.flush()
                cancel = values(guest.wait("EL0 timing:", 10))
                guest.wait("state=cancelled code=130")
                guest.wait("App resources restored")
                if smp > 1:
                    worker_before = worker_timer(guest)
                    guest.check("appterm 5 /boot/SPIN.ELF 2", "EL0 timeout test: infinite user loop.")
                    worker_spin = values(guest.wait("EL0 timing:", 15))
                    guest.wait("state=timeout code=124")
                    guest.wait("App resources restored")
                    worker_after = worker_timer(guest)
                    guest.check("appterm 10 /boot/SPIN.ELF 2", "EL0 timeout test: infinite user loop.")
                    time.sleep(0.1)
                    process.stdin.write(b"\x03")
                    process.stdin.flush()
                    worker_cancel = values(guest.wait("EL0 timing:", 10))
                    guest.wait("state=cancelled code=130")
                    guest.wait("App resources restored")
                guest.check("appshell", "OurOS EL0 shell.")
                time.sleep(IDLE_SECONDS)
                guest.send("echo shell-interrupt-input")
                while guest.wait("shell-interrupt-input", 10).strip() != "shell-interrupt-input":
                    pass
                guest.send("exit")
                shell = values(guest.wait("EL0 timing:"))
                guest.wait("App resources restored")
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
    spin_seconds = spin["elapsed_ms"] / 1000
    spin_interrupts = spin["boot_timer_interrupts"]
    assert spin_seconds >= 5 and spin_interrupts <= 2 * spin_seconds, spin
    assert 0 <= spin["elapsed_ms"] - spin["user_ms"] <= 100, spin
    # A periodic IRQ can arrive during initial dispatch, before suppression.
    # The cancellation must still complete before the one-second checkpoint.
    assert cancel["boot_timer_interrupts"] <= 1 and cancel["elapsed_ms"] < 1000, cancel
    assert shell["boot_timer_interrupts"] < 10 * shell["elapsed_ms"] / 1000, shell
    if smp > 1:
        expiries = worker_after["expiries"] - worker_before["expiries"]
        assert 1 <= expiries <= 2 * worker_spin["elapsed_ms"] / 1000, (expiries, worker_spin)
        assert worker_spin["boot_timer_interrupts"] <= 2 * worker_spin["elapsed_ms"] / 1000, worker_spin
        assert 0 <= worker_spin["elapsed_ms"] - worker_spin["user_ms"] <= 100, worker_spin
        assert worker_cancel["elapsed_ms"] < 500, worker_cancel
        print(f"PASS: a task pinned to CPU 1 took {expiries} local timer interrupts over "
              f"{worker_spin['elapsed_ms'] / 1000:.1f} s and woke on UART input.", flush=True)
    latency = {re.search(r"\"name\":\"(timer-\w+)\"", line)[1]: int(re.search(r"\"us\":(\d+)", line)[1])
               for line in perf}
    print(f"PASS: idle monitor took {rate:.1f} timer interrupts/s over {seconds:.1f} s (periodic tick 100/s); "
          f"1 ms sleep wakeup latency p50={latency['timer-p50']} us p99={latency['timer-p99']} us "
          f"max={latency['timer-max']} us.", flush=True)
    print(f"PASS: one running task took {spin_interrupts} timer interrupts in {spin_seconds:.1f} s.", flush=True)
    print("PASS: UART cancelled a running task before its next timer interrupt and woke an idle shell.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--smp", type=int, default=1)
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve(), options.smp)
