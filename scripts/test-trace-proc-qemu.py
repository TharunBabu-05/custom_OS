"""Check /proc/vmstat, /proc/PID/fd and the cost of tracing (kernel plan task 560).

`cat /proc/vmstat` must list the memory counters (free pages, page cache,
swap, watermarks, reclaim, OOM and transparent block counts). A spinning
service's `/proc/PID/fd` must list its open descriptors. The PERF
benchmark (fork, memory and pipe) runs with tracing off and then with the
flight recorder on; the Perfetto JSON from `trace dump` must hold its
events, and the cost of tracing is reported as the slowdown of the run.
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


class Log:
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


def perf_total(guest, log):
    mark = len(log.lines)
    guest.send("appterm 120 /boot/PERF.ELF")
    guest.wait("path=/boot/PERF.ELF state=exited code=0 ", 150)
    guest.wait("App resources restored", 30)
    return sum(int(value) for value in re.findall(r"\"us\":(\d+)", "\n".join(log.lines[mark:])))


def run(kernel, image):
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "trace.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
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
                mark = len(log.lines)
                guest.check("cat /proc/vmstat", "thp_fallbacks", 20)
                vmstat = "\n".join(log.lines[mark:])
                guest.check("svc start -n spinner -r 0 /boot/SPIN.ELF", "Service started")
                status = guest.check("svc status spinner", "Service name=spinner")
                pid = int(re.search(r"pid=(\d+)", status)[1])
                mark = len(log.lines)
                guest.send(f"cat /proc/{pid}/fd")
                time.sleep(1.5)
                fds = "\n".join(log.lines[mark:])
                guest.check("svc stop spinner", "active=no")
                perf_total(guest, log)
                untraced = perf_total(guest, log)
                guest.check("trace start", "Trace recording.")
                traced = perf_total(guest, log)
                guest.check("trace stop", "Trace stopped.")
                mark = len(log.lines)
                guest.check("trace dump", "TRACE JSON BEGIN", 30)
                guest.wait("TRACE JSON END", 120)
                trace = "\n".join(log.lines[mark:])
            finally:
                process.kill()
                process.wait()
    for counter in ("nr_free_pages", "nr_page_cache", "nr_swap_pages", "watermark_low", "reclaim_direct_runs",
                    "oom_kills", "thp_blocks"):
        assert re.search(rf"^{counter} \d+$", vmstat, re.M), (counter, vmstat)
    assert re.search(r"^\d+ (input|output|console)", fds, re.M), fds
    assert "\"syscall\"" in trace and "\"switch\"" in trace, trace[:2000]
    overhead = (traced - untraced) * 100 / untraced
    print(f"PASS: /proc/vmstat and /proc/{pid}/fd read; PERF ran {untraced} us untraced and {traced} us traced "
          f"({overhead:+.1f} %); the trace held syscall and switch events.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
