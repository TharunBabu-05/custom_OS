"""Boot the handoff-test kernel several times and check the randomized heap base (task 538).

With OUROS_KASLR the boot CPU puts the kernel heap arena, and the kernel
stacks at its top, in a random free L1 slot in [384, 509]. Each boot must
report a 1 GiB-aligned base in that range, with the stacks 64 MiB below its
end. QEMU's virt machine passes a DTB rng-seed, so the entropy must not be
the guessable timer. At least two of up to four boots must differ, and the
first boot runs a 100-child fork storm, so heap and kernel stack use at the
new base is exercised.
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
SLOT_MIN, SLOT_MAX = 384, 509


def boot(kernel, image, workload):
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "kaslr.img"
        shutil.copyfile(image, disk)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "1",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=monitor", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process)
            try:
                line = guest.wait("KASLR: heap base=", 30)
                guest.wait("Kernel monitor ready")
                if workload:
                    time.sleep(0.3)
                    guest.check("storageinit", "/boot: FAT32")
                    guest.check("irqinit", "GICv2 initialization")
                    guest.check("timerstart", "Periodic physical timer started")
                    guest.check("appterm 120 /boot/FORKCHK.ELF storm", "PASS: fork storm reaped 100 children", 140)
                    guest.wait("App resources restored", 60)
            finally:
                process.kill()
                process.wait()
    match = re.search(r"heap base=(0x[0-9a-fA-F]+) kernel stacks=(0x[0-9a-fA-F]+) slot=(\d+) entropy=(\S+)", line)
    assert match, line
    base, stacks, slot, entropy = int(match[1], 16), int(match[2], 16), int(match[3]), match[4]
    assert base == slot << 30 and SLOT_MIN <= slot <= SLOT_MAX, line
    assert stacks == base + (1 << 30) - (64 << 20), line
    assert entropy in ("rng-seed", "rndr"), line
    return base, entropy


def run(kernel, image):
    bases = []
    for attempt in range(4):
        base, entropy = boot(kernel, image, attempt == 0)
        bases.append(base)
        print(f"boot {attempt + 1}: heap base {base:#x} from {entropy}", flush=True)
        if len(set(bases)) >= 2:
            break
    assert len(set(bases)) >= 2, f"four boots used the same heap base {bases[0]:#x}"
    print(f"PASS: KASLR placed the kernel heap and stacks at {len(set(bases))} different bases in {len(bases)} boots, "
          "and a 100-child fork storm ran at the randomized base.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
