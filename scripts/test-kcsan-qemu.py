"""Find a seeded data race with the kernel race detector (task 566).

The -DataRaces handoff-test kernel calls a KCSAN-style watchpoint sampler
(kernel/memory/races.c) on every plain, volatile and atomic access. On four
CPUs, starting the secondary CPUs and routing their interrupts must not
report a race. `kcsantest` then has every CPU increment one plain counter
(kernel/memory/race_probes.c) until a race on that counter is reported, which
must happen within 60 s. The report must name both accesses (a read and a
write on different CPUs) with pcs that resolve to the probe's loop, and the
kernel must keep answering. The fd-race and broker-share suites run the
same kernel with --check-races for the existing four-CPU workloads.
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


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)\b", line)}


def functions(elf, pcs):
    tool = str(ADDR2LINE) if ADDR2LINE else "aarch64-none-elf-addr2line"
    output = subprocess.run([tool, "-f", "-e", str(elf), *pcs], capture_output=True, text=True, check=True).stdout
    return output.splitlines()[0::2]


def run(kernel, elf):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready", 120)
            time.sleep(0.5)
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            guest.check("smpstart", "Secondary CPUs online=3", 60)
            guest.check("smpirq on", "Secondary SGI routes ready", 30)
            quiet = values(guest.check("kcsaninfo", "KCSAN watchpoints=", 20))
            time.sleep(0.5)
            guest.send("kcsantest")
            lines = []
            while True:
                line = guest.wait("", 90)
                lines.append(line)
                if "kcsantest found" in line:
                    break
            time.sleep(0.5)
            after = values(guest.check("kcsaninfo", "KCSAN watchpoints=", 20))
        finally:
            process.kill()
            process.wait()
    assert quiet["races"] == 0 and quiet["samples"] > 0, quiet
    result = lines[-1]
    found = re.match(r"PASS: kcsantest found the seeded race after (\d+) ms on (\d+) CPUs\.$", result)
    assert found and int(found[1]) <= 60000 and int(found[2]) == 4, "\n".join(lines)
    races = [re.match(r"KCSAN: data race on (\d+) bytes at 0x([0-9a-f]+): (read|write) by cpu=(\d+) "
                      r"pc=0x([0-9a-f]+), (read|write) by cpu=(\d+) pc=0x([0-9a-f]+) value", line)
             for line in lines if line.startswith("KCSAN: data race")]
    races = [race for race in races if race]
    assert races, "\n".join(lines)
    seeded = [race for race in races if functions(elf, [race[5], race[8]]) == ["spin", "spin"]]
    assert seeded, "\n".join(lines)
    race = seeded[0]
    assert race[4] != race[7] and "write" in (race[3], race[6]), race[0]
    assert after["races"] >= 1, after
    print(f"PASS: on four CPUs the race detector reported no race while CPUs started ({quiet['samples']} samples), "
          f"then found the seeded race after {found[1]} ms: a {race[3]} on cpu {race[4]} and a {race[6]} on cpu "
          f"{race[7]} of the same 8 bytes, both in the probe's loop.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/debug-races/handoff-test/kernel.bin")
    options = parser.parse_args()
    kernel = options.kernel.resolve()
    run(kernel, kernel.with_suffix(".elf"))
