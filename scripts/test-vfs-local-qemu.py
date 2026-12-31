"""Check that file reads run on the calling CPU (kernel plan task 528) in QEMU.

The handoff-test kernel boots on four CPUs with an OurFS v7 /data partition.
A shell copies /boot/SHELL.ELF to /data/big, then two multicore shell
sessions run `wc` and `cmp` over both files. Worker CPUs must answer almost
every read from the pages the boot CPU published between rounds (the boot
file page cache and the checked v7 window), and `kernellatency` must show
that reads are no longer brokered to the boot CPU.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
UOS_SYS_READ = 5


class Transcript:
    """Keeps every console line for the final checks."""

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

    def command(self, command):
        pass


def boot(kernel, disk):
    args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
            "-m", "256", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
            str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=media",
            "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=media"]
    return subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def exact(guest, marker, seconds=90):
    """Wait for a line that is only the marker; the shell echoes commands."""
    end = time.monotonic() + seconds
    while True:
        line = guest.wait(marker, max(1, end - time.monotonic()))
        if line.strip() == marker:
            return


def values(line):
    return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "vfs-local.img"
        subprocess.run([sys.executable, str(ROOT / "scripts/mkfs-v7.py"), str(image), str(disk)], check=True)
        log = Transcript()
        with boot(kernel, disk) as process:
            guest = Console(process, log)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.check("irqinit", "GICv2 initialization")
                guest.check("timerstart", "Periodic physical timer started")
                guest.check("storageinit", "/boot: FAT32")
                guest.check("datainit", "/data: OurFS v7", 180)
                guest.check("datawrite on", "/data")
                guest.check("appshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                guest.send("cat /boot/SHELL.ELF > /data/big && echo copy-done")
                exact(guest, "copy-done")
                guest.send("exit")
                guest.wait("App resources restored", 30)
                guest.check("smpstart", "Secondary CPUs online=3")
                guest.check("smpirq on", "Secondary SGI routes ready")
                guest.check("kernellatency reset", "Kernel latency counters reset.")
                for _ in range(2):
                    guest.check("appsmpshell", "OurOS EL0 shell", 20)
                    time.sleep(0.5)
                    guest.send("wc /data/big && cmp /boot/SHELL.ELF /data/big && echo read-done")
                    exact(guest, "read-done")
                    guest.send("exit")
                    guest.wait("App resources restored", 60)
                reads = values(guest.check("fileinfo", "Worker cached reads"))
                misses = reads["boot_plan_miss"] + reads["v7_window"] + reads["v7_revision"]
                assert reads["hits"] >= 200, reads
                assert misses * 10 <= reads["hits"], reads
                assert reads["busy"] == 0 and reads["lock"] == 0, reads
                mark = len(log.lines)
                guest.check("kernellatency", "Kernel latency slice calls")
                guest.check("fileinfo", "Worker cached reads")
                report = log.lines[mark:]
                read = next((values(line) for line in report
                             if f"Kernel latency brokered svc{UOS_SYS_READ} " in line), None)
                calls = values(next(line for line in report if "Kernel latency slice calls" in line))
                local = read["local"] if read else reads["hits"]
                brokered = read["brokered"] if read else 0
                assert local >= 200 and brokered * 10 <= local, (read, calls)
                print(f"PASS: worker CPUs answered {reads['hits']} file reads from published pages with {misses} "
                      f"misses; READ ran on the calling CPU {local} times and was brokered {brokered} times "
                      f"(all slice calls: local={calls['local']} brokered={calls['brokered']}).", flush=True)
                guest.check("appsmpshell", "OurOS EL0 shell", 20)
                for mode, rounds in (("name-race", 256), ("v7-name-race", 24)):
                    mark = len(log.lines)
                    guest.check(f"run -t 120 /boot/FSCHK.ELF {mode}", "PASS: four-CPU name cache rename/unlink stress.", 125)
                    guest.wait("child exit=0", 20)
                    for cpu in range(4):
                        assert f"PASS: name race CPU {cpu} rounds {rounds}" in log.lines[mark:], log.lines[mark:]
                guest.send("exit")
                guest.wait("App resources restored", 30)
                guest.check("datacheck", "PASS: OurFS v7", 30)
                print("PASS: four pinned CPUs completed RAMFS and V7 cache rename/unlink checks.", flush=True)
            finally:
                process.kill()
                process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
