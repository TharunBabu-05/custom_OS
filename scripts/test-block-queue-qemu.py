"""Record block-queue throughput on QEMU's USB storage (kernel plan task 554).

`blkqbench` reads 256 single sectors from the mounted /boot device in random
and in sequential order, directly with block_read and through the block
request queue (elevator order, deadline dispatch, read merging). The
sequential queued run must merge reads into batches and finish faster than
the direct sequential run. The four times are printed for the record.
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
        disk = Path(directory) / "blockq.img"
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
                line = guest.check("blkqbench", "reads=256", 120)
            finally:
                process.kill()
                process.wait()
    assert line.startswith("Block queue"), line
    fields = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
    assert fields["sequential_merged"] > 0, line
    assert fields["sequential_queued_us"] < fields["sequential_direct_us"], line
    print(f"PASS: {line.strip()}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
