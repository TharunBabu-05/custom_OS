"""Exercise worker parking, resident restart and PSCI restart in QEMU."""

import argparse
from pathlib import Path
import runpy
import shutil
import tempfile


ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]


def run(kernel, image, log, cycles):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    command = [
        qemu, "-machine", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
        "-m", "256", "-display", "none", "-serial", "stdio", "-monitor", "none", "-kernel", kernel,
        "-append", "ouros.startup=monitor ouros.cache=wb-user", "-device", "qemu-xhci,id=xhci",
        "-drive", f"file={image},if=none,format=raw,id=boot,readonly=on", "-device",
        "usb-storage,bus=xhci.0,drive=boot",
    ]
    with Guest(qemu, kernel, image, 0, log, command=command) as guest:
        guest.wait("MMU enabled")
        guest.wait("Kernel monitor ready")
        guest.expect("irqinit", "GICv2 initialization: ok")
        guest.expect("timerstart", "Periodic physical timer started")
        guest.expect("storageinit", "/boot: FAT32 read-only")
        guest.send("appterm 1 /boot/SPIN.ELF")
        guest.wait("App resources restored")
        baseline = guest.expect("meminfo", r"managed_pages=(\d+) free_pages=(\d+) allocated_pages=(\d+)")[0]
        claims = guest.expect("resinfo", r"Resource claims: \d+/\d+")[0]
        for cycle in range(cycles):
            guest.expect("smpstart", "Secondary CPUs online=3")
            guest.expect("smpirq on", "Secondary SGI routes ready")
            guest.expect("smppark", "Secondary CPUs parked=3")
            guest.expect("smpstart", "Secondary CPUs online=3")
            guest.expect("smpipi", "PASS: SMP IPI replies=3")
            if cycle % 10 == 0 or cycle+1 == cycles:
                guest.send("appmulti -t 1 " + " ".join(["/boot/SPIN.ELF"] * 4))
                guest.wait("Multicore EL0 workers=3 peak=4", 12)
                for lane in range(4):
                    guest.wait(rf"process={lane} path=/boot/SPIN.ELF state=timeout code=124")
                guest.wait("App resources restored")
            guest.expect("smpstop park", "Secondary CPUs stopped; restart available.")
            guest.expect("smpstart", "Secondary CPUs online=3")
            guest.expect("smpstop", "Secondary CPU stacks released.")
            guest.expect("meminfo", baseline)
            guest.expect("resinfo", claims)
        if any("FATAL:" in line or "unverified" in line or "requires reboot" in line for line in guest.lines):
            raise RuntimeError(f"Unexpected worker failure. See {log}")
        guest.expect("fileinfo", "Open files: 0/16")
        guest.poweroff()
    print(f"PASS: {cycles} SMP park, resume, resident-stop and PSCI restart cycles with resources restored.")


def verify_startup(kernel, image, logs):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    memory = []
    with tempfile.TemporaryDirectory(dir=logs) as scratch:
        # Two CPUs leave one worker, too few for multicore EL0: the shell must
        # still start, on the boot CPU.
        for mode, option, cpus in (("auto", "", 4), ("off", " ouros.smp=off", 4), ("pair", "", 2)):
            disk = Path(scratch) / f"startup-{mode}.img"
            shutil.copyfile(image, disk)
            with Guest(qemu, kernel, disk, 0, logs / f"smp-startup-{mode}.log",
                       append="ouros.startup=shell" + option, smp=cpus) as guest:
                guest.wait("Boot menu", 60)
                guest.send("1")
                if mode == "auto":
                    guest.wait("Startup SMP: routed EL0 workers ready")
                elif mode == "pair":
                    guest.wait("Startup SMP: boot CPU shell")
                guest.wait("OurOS EL0 shell")
                guest.app("run /boot/HELLO.ELF", "Hello from an OurOS EL0 application.")
                guest.send("exit")
                if mode == "auto":
                    guest.wait("Multicore EL0 workers=3")
                guest.wait("App resources restored")
                memory.append(guest.wait(r"PLATFORM_MEMORY_V1 managed_bytes=0x[0-9a-f]+ allocated_bytes=0x[0-9a-f]+")[0])
                guest.expect("fileinfo", "Open files: 0/16")
                if any("cleanup unverified" in line for line in guest.lines):
                    raise RuntimeError("Automatic startup left secondary workers active")
                guest.poweroff()
    if len(set(memory)) != 1:
        raise RuntimeError(f"Automatic startup memory drift: {memory}")
    print("PASS: default multicore startup, opt-out, two-CPU startup and equal post-shell page counts.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--cycles", type=int, choices=range(1, 101), default=100)
    args = parser.parse_args()
    logs = ROOT / "build/handoff-test"
    logs.mkdir(parents=True, exist_ok=True)
    run(args.kernel.resolve(), args.image.resolve(), logs / "smp-lifecycle.log", args.cycles)
    verify_startup(args.kernel.resolve(), args.image.resolve(), logs)
