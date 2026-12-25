"""Check the OOM policy and memory-pressure descriptor in QEMU (kernel plan task 536).

A 48 MiB guest (the memory-vm setup of scripts/test-qemu-memory.py) runs
`OOMCHK.ELF pressurefd`, which must see its memory-pressure descriptor
become readable and read a notice while filling memory. Then the
existing OOMCHK exhaustion scenario must stop the expected leaf child and
the kernel must print a structured `OOM: stopped` report that `oominfo`
repeats, with the shell still answering afterwards.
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


def run(kernel, image):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "oom.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "48", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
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
                guest.check("appshell", "OurOS EL0 shell", 20)
                time.sleep(0.5)
                guest.check("run -t 30 /boot/OOMCHK.ELF pressurefd", "PASS: memory-pressure descriptor reported", 40)
                guest.wait("child exit=0", 10)
                guest.send("run -t 30 /boot/OOMCHK.ELF")
                report = guest.wait("OOM: stopped pid=", 40)
                guest.wait("PASS: physical pressure reaped", 40)
                guest.wait("child exit=0", 10)
                guest.check("echo still-here", "still-here", 10)
                guest.send("exit")
                guest.wait("App resources restored", 30)
                guest.check("oominfo", "OOM requests=")
                last = guest.wait("OOM last victim path=", 10)
            finally:
                process.kill()
                process.wait()
    fields = dict(re.findall(r"(\w+)=(\S+)", report))
    assert fields["reason"] == "no-memory-after-reclaim" and int(fields["allowance"]) > 0, report
    assert int(fields["score_permille"]) <= 1000 and fields["path"].endswith(".ELF"), report
    assert "service=no" in last and f"score_permille={fields['score_permille']}" in last, (report, last)
    print(f"PASS: the pressure descriptor reported pressure, the OOM policy stopped {fields['path']} "
          f"(score {fields['score_permille']} per mille of its allowance) with a structured report, and the shell "
          "kept answering.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
