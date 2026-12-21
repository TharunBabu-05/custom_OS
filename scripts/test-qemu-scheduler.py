"""Verify IRQ preemption and realtime scheduling on a four-CPU QEMU guest."""

from pathlib import Path
import argparse
import re
import runpy
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
Console = runpy.run_path(str(ROOT / "scripts/test-qemu-diagnostics.py"))["Console"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"


def audit_pages(guest):
    guest.check("pageaudit", "PASS: PMM buddy/bitmap accounting.")
    row = guest.wait("Buddy free pages=")
    match = re.search(r"Buddy free pages=(\d+) bitmap free pages=(\d+) largest_order=(\d+)", row)
    free, bitmap, largest = map(int, match.groups())
    total, highest = 0, 0
    for pool in range(4):
        row = guest.wait(f"Buddy pool={pool} blocks_by_order=")
        counts = list(map(int, row.split("blocks_by_order=")[1].strip().split(",")))
        assert len(counts)==11, row
        total += sum(count*(1<<order) for order,count in enumerate(counts))
        highest=max(highest,max((order for order,count in enumerate(counts) if count),default=0))
    assert total==free==bitmap and highest==largest, (total,free,bitmap,highest,largest)
    return free


def run(image, kernel):
    args = [QEMU, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
            "-smp", "4", "-m", "256", "-display", "none", "-monitor", "none", "-serial", "stdio",
            "-kernel", kernel, "-append", "ouros.startup=monitor", "-global", "virtio-mmio.force-legacy=false",
            "-drive", f"file={image},if=none,format=raw,readonly=on,id=boot",
            "-device", "virtio-blk-device,drive=boot",
            "-netdev", "user,id=lan", "-device", "virtio-net-device,netdev=lan",
            "-device", "virtio-rng-device"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
        guest = Console(process)
        try:
            guest.wait("Kernel monitor ready")
            guest.check("irqinit", "GICv2 initialization")
            guest.check("timerstart", "Periodic physical timer started")
            initial=audit_pages(guest)
            guest.check("pagerun 7 8 0 all", "Allocated slot=0")
            assert audit_pages(guest)==initial-7
            guest.check("pagetrim 0 3", "Trimmed slot=0")
            assert audit_pages(guest)==initial-3
            guest.check("pagefree 0", "Freed slot=0")
            assert audit_pages(guest)==initial
            guest.check("preempttest", "PASS: timer preemption preserved EL1 registers")
            line = guest.check("taskinfo", "EL1 timer preemptions=")
            assert re.search(r"preemptions=[1-9]\d* deferred=[1-9]\d*", line), line
            print(line)
            line = guest.wait("EL1 compute preemptions=")
            assert re.search(r"preemptions=[1-9]\d*", line), line
            print(line)
            guest.check("storageinit", "/boot: FAT32")
            guest.check("qnet up", "virtio-net DHCP started")
            for _ in range(40):
                if "virtio-net ready" in guest.check("qnet", " address="):
                    break
                time.sleep(0.5)
            else:
                raise RuntimeError("QEMU DHCP did not publish the loopback route")
            guest.check("smpstart", "Secondary CPUs online=3")
            audit_pages(guest)
            guest.check("smpmem 4", "PASS: SMP memory workers=3 rounds=4")
            guest.wait("PASS: SMP heap allocation, growth and release cycles=16")
            audit_pages(guest)
            guest.check("smppark 0x2", "Secondary CPUs parked=1")
            guest.check("smpmem 2", "PASS: SMP memory workers=2 rounds=2")
            guest.wait("PASS: SMP heap allocation, growth and release cycles=6")
            guest.check("smpstart 0x2", "Secondary CPUs online=3")
            guest.check("smpmem 2", "PASS: SMP memory workers=3 rounds=2")
            guest.wait("PASS: SMP heap allocation, growth and release cycles=8")
            audit_pages(guest)
            print("PASS: SMP memory leases and buddy accounting across worker park and restart.")
            guest.check("smpirq on", "Secondary SGI routes ready")
            guest.check("proclimits 16 3", "Process capacity:")
            guest.send("appmulti -t 12 -n 4 /boot/RTCHK.ELF")
            cpus = set()
            for _ in range(4):
                line = guest.wait("PASS: RTCHK CPU", 18)
                cpus.add(int(re.search(r"RTCHK CPU (\d)", line)[1]))
                print(line)
            assert cpus == {0, 1, 2, 3}, cpus
            guest.wait("App resources restored")
            audit_pages(guest)
            guest.check("smpirq off", "Secondary SGI routes released")
            guest.check("smpstop", "Secondary CPU stacks released")
            guest.check("qnet down", "virtio-net stopped")
            audit_pages(guest)
            print("PASS: SMP scheduling, priority inheritance, EDF and resource cleanup.")
        finally:
            process.kill()
            process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    options = parser.parse_args()
    run(options.image.resolve(), options.kernel.resolve())
