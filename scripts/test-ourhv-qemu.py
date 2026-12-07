"""Verify OurHV's nested guest, vCPU scheduling and restart on a scratch disk."""

import argparse
from pathlib import Path
import runpy
import tempfile


ROOT = Path(__file__).resolve().parents[1]
qemu = runpy.run_path(str(ROOT / "scripts/perf-bench.py"))
OUT = qemu["OUT"]


def stop(guest):
    guest.check("exit", "App resources restored")
    guest.check("hvinfo", "OurHV v2 VMs=0 pages=0")
    guest.check("fileinfo", "Open files: 0/16")
    guest.check("poweroff", "Poweroff: storage synchronized and idle")
    if guest.process.wait(timeout=10):
        raise RuntimeError("The outer guest did not shut down cleanly")


def run(image, kernel, emulator, stock=None):
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT, prefix="ourhv-") as directory:
        disk = Path(directory) / "guest-test.qcow2"
        with qemu["guest_machine"](emulator, kernel, image, disk, cpus=2) as (guest, mount):
            if "extents v6" in mount:
                guest.check("datawrite on", "extents v6 writable")
            guest.check("hvtest", "PASS: OurHV guest boot")
            guest.check("appshell", "OurOS EL0 shell")
            guest.send("runlim 0 /boot/OURVM.ELF check")
            guest.wait("ourvm: EL2 device unavailable or access denied")
            guest.wait("child exit=1")
            guest.send("run -t 45 /boot/OURVM.ELF check")
            print(guest.wait("PASS: OurHV mapped more than 1024 pages", 55))
            print(guest.wait("PASS: OurHV round robin", 55))
            guest.wait("child exit=0")
            print(guest.check("ourvm netcheck", "PASS: OurHV VirtIO-net framed RX, TX and vGIC completion."))
            guest.wait("child exit=0")
            guest.check("datagen > /data/hv-live.img", "child exit=0")
            guest.send("ourvm boot /boot/HVGUEST.BIN /data/hv-live.img /data/hv-live.cp")
            guest.wait("OurOS guest shell", 15)
            guest.check("inc", "sector=01")
            guest.check("irq", "virtual timer IRQ delivered")
            guest.check("hold", "guest secondary online")
            guest.check("save", "ourvm: checkpoint committed")
            guest.wait("guest resumed")
            guest.check("release", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("smp", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            print("PASS: nested guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("quit", "child exit=0")
            stop(guest)
        with qemu["guest_machine"](emulator, kernel, image, disk, cpus=2, reuse=True) as (guest, mount):
            if "extents v6" in mount:
                guest.check("datawrite on", "extents v6 writable")
            guest.check("appshell", "OurOS EL0 shell")
            guest.check("ourvm load /data/hv-live.cp", "guest resumed")
            guest.check("release", "PASS: guest CPU_ON, distinct affinity, and targeted SGI.")
            guest.check("read", "sector=01")
            guest.check("irq", "virtual timer IRQ delivered")
            guest.check("inc", "sector=02")
            guest.check("quit", "child exit=0")
            guest.check("ourvm load /data/hv-live.cp", "ourvm: restore failed")
            guest.wait("child exit=1")
            stop(guest)
        if stock:
            stock_disk = Path(directory) / "stock-test.qcow2"
            with qemu["guest_machine"](emulator, kernel, image, stock_disk, cpus=2) as (guest, _):
                guest.check("appshell", "OurOS EL0 shell")
                status = guest.check(f"run -t 180 /boot/OURVM.ELF kernelcheck {stock}", "child exit=", 200)
                proof = "PASS: OurHV booted the unmodified OurOS kernel ELF to its monitor."
                if status != "child exit=0" or proof not in guest.recent:
                    raise RuntimeError("\n".join(guest.recent))
                print(proof)
                stop(guest)
    print("PASS: nested OurOS console and disk persisted across the outer QEMU restart.")
    print("PASS: restored both vCPUs and device state, rejected a stale disk checkpoint, and released all resources.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=OUT / "kernel.bin")
    parser.add_argument("--qemu", type=Path, default=qemu["QEMU"])
    parser.add_argument("--stock", help="Guest path to the unmodified QEMU virt kernel ELF")
    args = parser.parse_args()
    run(args.image.resolve(strict=True), args.kernel.resolve(strict=True), args.qemu.resolve(strict=True), args.stock)
