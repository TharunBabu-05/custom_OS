"""Report seeded soft and hard lockups on the boot CPU and a worker (task 585).

On four CPUs the handoff-test kernel's lockup detector must stay quiet while
the CPUs start, route their interrupts, sit idle and run a multicore user
workload. `lockuptest` then seeds four hangs, one at a time:

- soft 0: the boot CPU spins with interrupts on and never schedules;
- hard 0: the boot CPU spins with interrupts masked;
- soft N: a worker CPU spins with interrupts on;
- hard N: a worker CPU spins with interrupts masked.

Each must be reported exactly once, as its own kind and CPU, with a
backtrace that names the probe (in the kernel's own symbols and with
addr2line), and then as recovered. A soft report comes after at least 2 s
and a hard one after at least 5 s. The kernel must keep answering and
lockupinfo must count every report.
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
ADDR2LINE = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-addr2line.exe"), None)
CASES = [("soft", 0), ("hard", 0), ("soft", 2), ("hard", 3)]
PROBE = {"soft": "lockup_probe_soft", "hard": "lockup_probe_hard"}


def functions(elf, pcs):
    tool = str(ADDR2LINE) if ADDR2LINE else "aarch64-none-elf-addr2line"
    output = subprocess.run([tool, "-f", "-e", str(elf), *pcs], capture_output=True, text=True, check=True).stdout
    return output.splitlines()[0::2]


def collect(guest, until, timeout):
    lines, deadline = [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = guest.wait("", max(1, deadline - time.monotonic()))
        lines.append(line)
        if until in line:
            return lines
    raise RuntimeError(f"no {until!r}:\n" + "\n".join(lines))


def quiet(guest, seconds):
    """Read console output for a while; return the lines seen."""
    lines, deadline = [], time.monotonic() + seconds
    while time.monotonic() < deadline:
        try:
            lines.append(guest.wait("", max(0.5, deadline - time.monotonic())))
        except Exception:  # the console's wait raises when nothing arrives in time
            break
    return lines


def info(guest):
    guest.send("lockupinfo")
    lines = collect(guest, "CPU 3 armed=", 20)
    return {int(m[1]): {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
            for line in lines for m in [re.match(r"CPU (\d+) armed=", line)] if m}


def check_case(elf, kind, cpu, lines):
    reports = [line for line in lines if re.match(r"LOCKUP: (soft|hard) cpu=", line)]
    assert len(reports) == 1, (kind, cpu, "\n".join(lines))
    head = re.match(rf"LOCKUP: {kind} cpu={cpu} stuck_ms=(\d+) ", reports[0])
    assert head, (kind, cpu, reports[0])
    assert int(head[1]) >= (2000 if kind == "soft" else 5000), reports[0]
    start = lines.index(reports[0])
    frames = []
    for line in lines[start + 1:]:
        frame = re.match(r"LOCKUP:   #\d+ 0x([0-9a-f]+)(?: (\S+)\+0x[0-9a-f]+)?$", line)
        if frame:
            frames.append(frame)
        elif not line.startswith("LOCKUP:   "):
            break
    assert frames, (kind, cpu, "\n".join(lines[start:]))
    assert any(frame[2] == PROBE[kind] for frame in frames), (kind, cpu, "\n".join(lines[start:]))
    assert PROBE[kind] in functions(elf, [frame[1] for frame in frames]), (kind, cpu, "\n".join(lines[start:]))
    recovered = [line for line in lines if re.match(rf"LOCKUP: cpu={cpu} recovered after (\d+) ms$", line)]
    assert len(recovered) == 1, (kind, cpu, "\n".join(lines))
    return int(head[1])


def run(kernel, elf, image):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor"]
    if image:
        args += ["-drive", f"file={image},if=none,format=raw,id=m,snapshot=on", "-device", "qemu-xhci,id=xhci,p3=0",
                 "-device", "usb-storage,bus=xhci.0,drive=m"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process, lockups=True)
        results, control = [], []
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            if image:
                guest.check("storageinit", "/boot: FAT32", 60)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("smpstart", "Secondary CPUs online=3", 60)
            guest.check("smpirq on", "Secondary SGI routes ready", 30)
            before = info(guest)
            # Idle, then a multicore workload: no report.
            control += quiet(guest, 8)
            if image:
                guest.send("appmulti -t 30 -n 4 /boot/FPCHK.ELF")
                control += collect(guest, "App resources restored", 120)
            control += quiet(guest, 3)
            for kind, cpu in CASES:
                guest.send(f"lockuptest {kind} {cpu}")
                lines = collect(guest, "released.", 60)
                lines += quiet(guest, 1.5)
                results.append((kind, cpu, lines))
            guest.check("smpinfo", "Secondary CPU", 20)
            after = info(guest)
        finally:
            process.kill()
            process.wait()
    assert not [line for line in control if "LOCKUP" in line], "\n".join(control)
    assert all(before[n]["armed"] == 1 for n in range(4)), before
    assert all(before[n]["soft_reports"] == before[n]["hard_reports"] == 0 for n in range(4)), before
    stuck = [check_case(elf, kind, cpu, lines) for kind, cpu, lines in results]
    for kind, cpu in CASES:
        assert after[cpu][f"{kind}_reports"] >= 1, (kind, cpu, after)
    assert sum(after[n]["soft_reports"] + after[n]["hard_reports"] for n in range(4)) == len(CASES), after
    assert sum(after[n]["recoveries"] for n in range(4)) == len(CASES), after
    print(f"PASS: four CPUs stayed quiet while starting, idle{' and running a multicore app' if image else ''}; "
          f"the seeded soft and hard lockups on the boot CPU and on workers were each reported once "
          f"(after {', '.join(f'{ms} ms' for ms in stuck)}) with the probe in the backtrace, then recovered, "
          "and the kernel kept answering.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path, nargs="?", help="boot image for the multicore app control run")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    kernel = options.kernel.resolve()
    run(kernel, kernel.with_suffix(".elf"), options.image.resolve() if options.image else None)
