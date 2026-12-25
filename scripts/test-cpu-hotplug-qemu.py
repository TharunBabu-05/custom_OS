"""Take a CPU offline and back online 100 times (kernel plan task 545).

On a four-CPU QEMU guest with secondary SGIs on, `cpu cycle 0x2 100` sends
an IPI round to the other secondaries, then powers CPU 0x2 off with PSCI
CPU_OFF (its UART and SGI routes move first), then brings it back with
CPU_ON, 100 times. Every cycle must complete and the free page count must
be unchanged, so no stack, magazine or page lease is stranded. With the CPU
offline, a multicore run of six FPCHK processes must use the remaining CPUs
and pass; then the CPU comes back online.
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
CYCLES = 100
PASS = "PASS: FP/SIMD fresh zero state, V0-V31 and FPCR preserved"


class Log:
    """Keeps every console line for the counts at the end."""

    def __init__(self):
        self.lines = []

    def capture(self, stream, emit):
        for line in stream:
            self.lines.append(line.decode(errors="replace").rstrip())
            emit(line)

    def assertion(self, marker):
        pass

    def missing(self, eof):
        pass


def run(kernel, image):
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "hotplug.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("storageinit", "/boot: FAT32")
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("smpstart", "Secondary CPUs online=3", 30)
                guest.check("smpirq on", "Secondary SGI routes ready")
                cycle = guest.check(f"cpu cycle 0x2 {CYCLES}", "CPU cycle", 300)
                guest.check("cpu offline 0x2", "offline (PSCI CPU_OFF).", 30)
                mark = len(log.lines)
                guest.check("proclimits 7 3", "Process capacity: foreground=7")
                guest.send("appmulti -t 30 -n 6 /boot/FPCHK.ELF")
                summary = guest.wait("Multicore EL0 workers=", 120)
                guest.wait("App resources restored", 60)
                run_lines = log.lines[mark:]
                guest.check("cpu online 0x2", "back online.", 30)
            finally:
                process.kill()
                process.wait()
    assert cycle.startswith("PASS"), cycle
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", cycle)}
    assert fields["offline"] == CYCLES and fields["online"] == CYCLES, cycle
    assert fields["free_pages_before"] == fields["after"], cycle
    workers = int(re.search(r"workers=(\d+)", summary)[1])
    passes = "\n".join(run_lines).count(PASS)
    assert workers == 2, summary
    assert passes == 6, f"{passes} of 6 FPCHK runs passed with a CPU offline"
    print(f"PASS: {CYCLES} offline/online cycles of CPU 0x2 completed with {fields['peer_ipi_replies']} peer IPI "
          f"replies and no page stranded; with it offline, six FPCHK processes ran on {workers} workers and passed.",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
