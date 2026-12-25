"""Check kernel memory hardening (kernel plan task 559).

`hardentest` walks the kernel's page tables: no page may be both writable
and executable at EL1. It then stores to kernel text and to read-only data
and fetches an instruction from a heap page through the MMU probe handler;
each access must fault and be contained. Boot must have sealed the
ro_after_init section read-only (task 564), and a store to it must fault
too. The run uses `-cpu max`, which has PAC and BTI: the kernel is built
with -mbranch-protection=standard, so it must sign return addresses with
instruction key A and guard its text, and a forged return address and a
branch to a non-landing pad must each fault and be contained.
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
        disk = Path(directory) / "harden.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "max", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                guest.wait("Kernel monitor ready")
                time.sleep(0.3)
                guest.send("hardentest")
                mappings = guest.wait("Kernel mappings pages:", 30)
                cpu = guest.wait("CPU PAC=", 30)
                sealed = guest.wait("ro_after_init pages=", 30)
                verdict = guest.wait(": kernel", 30)
            finally:
                process.kill()
                process.wait()
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", mappings)}
    assert fields["writable_and_executable"] == 0 and fields["executable"] > 0, mappings
    assert verdict.startswith("PASS"), verdict
    assert re.search(r"ro_after_init pages=[1-9]\d* sealed, write faulted", sealed), sealed
    assert "PAC_key_A=enabled forged_return=faulted" in cpu and "BTI_text=guarded bad_branch=faulted" in cpu, cpu
    print(f"PASS: {mappings.strip()}; {cpu.strip()}; {sealed.strip()}; text, read-only data, ro_after_init and "
          "heap execution faults contained.",
          flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
