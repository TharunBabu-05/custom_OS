"""Verify the common register core and mapping contract on all QEMU targets."""

import argparse
import hashlib
from pathlib import Path
import runpy
import shutil
import struct
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CROSS = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
FAT = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))["Fat"]


def image_digest(disk):
    with disk.open("rb") as stream:
        stream.seek(454)
        volume = FAT(stream, *struct.unpack("<II", stream.read(8)))
        return hashlib.sha256(volume.contents(b"PORTDIAGELF")).hexdigest()


def arm_topology(output):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    kernel = ROOT / "build/handoff-test/kernel.bin"
    for cpus, memory in ((1, 48), (2, 256), (4, 5120)):
        command = [qemu, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
                   "-smp", str(cpus), "-m", str(memory), "-display", "none", "-monitor", "none",
                   "-serial", "stdio", "-kernel", kernel, "-append", "ouros.startup=monitor"]
        log = output / f"aarch64-{cpus}cpu-{memory}MiB.log"
        with CROSS["Guest"](qemu, kernel, None, 0, log, command=command, serial_socket=True) as guest:
            guest.wait("Kernel monitor ready", 60)
            guest.expect("cpulist", rf"DT CPUs={cpus} ")
            for _ in range(cpus):
                guest.wait(r"CPU topology v1 affinity=0x[0-9a-f]+ model=arm,cortex-a76 ")
            totals = {}
            free_before = {}
            guest.send("memzones")
            for zone in ("dma32", "high"):
                row = guest.wait(rf"Memory zone v1 {zone} ram_pages=(\d+) reserved_pages=(\d+) "
                                 r"managed_pages=(\d+) free_pages=(\d+)")
                ram, reserved, managed, free = map(int, row.groups())
                assert ram == reserved + managed and free <= managed, row.string
                totals[zone] = managed
                free_before[zone] = free
            assert bool(totals["high"]) == (memory > 4096), totals
            for zone in (["low32", "high"] if totals["high"] else ["low32"]):
                run = guest.expect(f"pagerun 32 32 64 {zone}",
                                   r"Allocated slot=0 physical=(0x[0-9a-f]+) bytes=131072")
                physical = int(run[1], 16)
                assert physical % 131072 == 0 and (physical >= 1 << 32) == (zone == "high"), run.string
                guest.expect("pagefree 0", "Freed slot=0")
            if not totals["high"]:
                guest.expect("pagerun 1 1 0 high", "No suitable physical page run")
            guest.send("memzones")
            for zone, free in free_before.items():
                guest.wait(rf"Memory zone v1 {zone} .* free_pages={free} ")
            guest.expect("irqinit", "GICv2 initialization: ok")
            guest.expect("timerstart", "Periodic physical timer started")
            if cpus > 1:
                guest.expect("smpstart", rf"Secondary CPUs online={cpus - 1}")
                guest.expect("smpirq on", "Secondary SGI routes ready")
                guest.expect("smpirq off", "Secondary SGI routes released")
                guest.expect("smpstop", "Secondary CPU stacks released")
        print(f"PASS: AArch64 {cpus} CPUs, {memory} MiB, memory zones and CPU lifecycle.", flush=True)


def arm_limits(guest):
    guest.expect("exit", "App resources restored")
    guest.expect("svc start -n tight -r 0 -L 20 2 5 100 /boot/PORTDIAG.ELF limits", "Service started")
    for _ in range(20):
        row = guest.expect("svc status tight", r"^Service name=tight.*$")[0]
        if "active=no" in row:
            assert "last_code=0 cleanup=ok" in row and "charged_pages=0 open_descriptors=0" in row, row
            break
    else:
        raise RuntimeError("Descriptor-limited service did not finish")
    guest.expect("svc start -n cpu -r 0 -L 64 2 5 100 /boot/SPIN.ELF", "Service started")
    guest.expect("svc start -n peer -r 0 -L 20 2 5 100 /boot/PORTDIAG.ELF limits", "Service started")
    for _ in range(20):
        row = guest.expect("svc status cpu", r"^Service name=cpu.*$")[0]
        peer = guest.expect("svc status peer", r"^Service name=peer.*$")[0]
        if "active=no" in peer and "throttled=" in row and "throttled=0" not in row:
            assert "last_code=0 cleanup=ok" in peer, peer
            break
    else:
        raise RuntimeError("Expected CPU throttling and successful independent service")
    guest.expect("svc stop cpu", r"active=no .*cleanup=ok")
    guest.expect("fileinfo", "Open files: 0/16")


def verify(arch, source, output):
    with tempfile.TemporaryDirectory(dir=output) as work:
        disk = Path(work) / "disk.img"
        shutil.copyfile(source, disk)
        digest = image_digest(disk)
        with CROSS["start"](arch, disk, output / f"{arch}.log", serial_socket=True) as guest:
            if arch == "aarch64":
                guest.boot(data_expected="/data: (OurOS|OurFS v7)")
                guest.expect("appshell", "OurOS EL0 shell")
            else:
                CROSS["shell"](guest, arch)
            guest.send("run /boot/PORTDIAG.ELF")
            guest.wait(rf"^Core image SHA256 {digest}$")
            guest.wait("PASS: portable register core, private file mapping and fork visibility.")
            guest.wait(r"^child exit=0$")
            if arch == "aarch64":
                arm_limits(guest)
                guest.poweroff()
            else:
                CROSS["stop"](guest, arch)
    print(f"PASS: {arch} core source digest, mapping, PI futex and exit cleanup.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "build/runtime-portability")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    arm_topology(args.output)
    sources = {"aarch64": args.image, **{arch: ROOT / path for arch, path in CROSS["DISKS"].items()}}
    for arch, disk in sources.items():
        verify(arch, disk.resolve(strict=True), args.output)


if __name__ == "__main__":
    main()
