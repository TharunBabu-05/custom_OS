"""Run the user-space init and its configuration (kernel plan task 553).

The monitor writes a configuration to /init.cfg and starts `INIT.ELF
/init.cfg`. Init must start a respawning spinner, a respawning program that
faults, and a one-shot HELLO. It must reap HELLO, restart the faulting
program three times and then stop restarting it. After three seconds it
must shut down cleanly: SIGTERM to the spinner, reap it, exit 0. Booting
with `ouros.startup=init` runs the program from /boot/INIT.CFG as PID 1,
adopts a grandchild after its parent exits and reaps its exit code.
"""

import argparse
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DIAG = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))
Console = DIAG["Console"]
CONFIG = ("respawn spinner /boot/SPIN.ELF; respawn crasher /boot/FAULT.ELF; once hello /boot/HELLO.ELF; "
          "shutdown 3")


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


def run(kernel, image):
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "init.img"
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
                guest.check("proclimits 6 3", "Process capacity: foreground=6")
                guest.send(f"write /init.cfg {CONFIG}")
                time.sleep(0.5)
                guest.send("appterm 60 /boot/INIT.ELF /init.cfg")
                guest.wait("init: clean shutdown", 60)
                guest.wait("path=/boot/INIT.ELF state=exited code=0 ", 30)
                guest.wait("App resources restored", 30)
            finally:
                process.kill()
                process.wait()
    text = "\n".join(log.lines)
    for marker in ("init: started spinner", "init: started crasher", "init: started hello",
                   "init: hello exited code=0", "init: restarting crasher (3 of 3)",
                   "init: crasher stopped after 3 restarts", "init: spinner stopped with SIGTERM",
                   "init: clean shutdown, 1 still running were stopped"):
        assert marker in text, (marker, text[-2500:])
    assert "init: restarting hello" not in text and "init: restarting spinner" not in text, text[-2500:]
    print("PASS: init started three jobs, reaped the one-shot job, restarted the faulting job three times and "
          "stopped it, then stopped the spinner with SIGTERM and shut down cleanly.", flush=True)


def boot_init(kernel, image):
    ab = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
    format_v7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
    config = b"once orphan /boot/ORPHAN.ELF adopt\n"
    log = Log()
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
        disk = Path(directory) / "boot-init.img"
        format_v7(image, disk, 32)
        with disk.open("r+b") as stream:
            mbr = stream.read(512)
            fat = ab["Fat"](stream, *struct.unpack_from("<II", mbr, 454))
            # The CI fixture has no INIT.CFG. Preserve an existing configuration
            # on a disposable image by renaming its short directory entry.
            if fat.find(b"INIT    CFG"):
                assert not fat.find(b"OLDINIT CFG")
                for lba in fat.chain(2):
                    sector = ab["read"](stream, lba)
                    for offset in range(0, 512, 32):
                        if sector[offset:offset + 11] == b"INIT    CFG":
                            sector[offset:offset + 11] = b"OLDINIT CFG"
                            ab["write"](stream, lba, sector)
                assert not fat.find(b"INIT    CFG")
            fat.add_file(b"INIT    CFG", config)
        args = [str(DIAG["QEMU"]), "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
                "-m", "512", "-display", "none", "-monitor", "none", "-net", "none", "-serial", "stdio", "-kernel",
                str(kernel), "-append", "ouros.startup=init ouros.root=v7", "-drive", f"file={disk},if=none,format=raw,id=m",
                "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=m"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            guest = Console(process, log)
            try:
                guest.wait("Root mounted: OurFS v7 at /.", 45)
                guest.wait("init: running as PID 1", 45)
                guest.wait("Init shut down cleanly; serial monitor available.", 30)
            finally:
                process.kill()
                process.wait()
    text = "\n".join(log.lines)
    assert "orphan: adopted by PID 1" in text, text[-2500:]
    assert any("init: adopted child pid=" in line and line.endswith("reaped code=17") for line in log.lines), text[-2500:]
    assert "App resources restored; monitor ready." in text, text[-2500:]
    print("PASS: boot-selected PID 1 adopted and reaped an orphan, then exited with its resources restored.", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.kernel.resolve(), options.image.resolve())
    boot_init(options.kernel.resolve(), options.image.resolve())
