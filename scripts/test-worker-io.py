"""Verify worker RAMFS, descriptor wait identity and VirtIO completions on QEMU."""

import argparse
from pathlib import Path
import re
import runpy
import socket
import struct
import subprocess
from tempfile import TemporaryDirectory
import time

ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]


def make_disk(source, output, work):
    compiler = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"))
    app = work / "WORKIO.ELF"
    subprocess.run([compiler, "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
                    "-fno-stack-protector", "-fno-pie", "-fno-pic", "-mgeneral-regs-only", "-mno-outline-atomics",
                    "-ffunction-sections", "-fdata-sections", "-nostdlib", "-Iinclude", "-Iuser/runtime",
                    "-Wl,--build-id=none,--gc-sections,-z,max-page-size=4096,-T,user/runtime/user.ld",
                    "user/runtime/start.S", "user/runtime/sigreturn.S", "tests/aarch64_worker_io.c", "kernel/process/app_args.c",
                    "lib/memory.c", "-o", app], cwd=ROOT, check=True)
    data = work / "data.bin"
    with source.open("rb") as image:
        image.seek(470)
        start, sectors = struct.unpack("<II", image.read(8))
        image.seek(start * 512)
        data.write_bytes(image.read(sectors * 512))
    apps = [ROOT / "build/apps" / f"{name}.ELF" for name in ("SHELL", "TMRCHK", "CAT", "WC")]
    writer = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"]
    writer(output, data, apps + [app])


def run(kernel, disk, log, check_locks=False):
    qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
    with socket.socket() as port_sock:
        port_sock.bind(("127.0.0.1", 0))
        port = port_sock.getsockname()[1]
    command = [qemu, "-machine", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-smp", "4",
               "-m", "256", "-display", "none", "-serial", "stdio", "-monitor", "none", "-kernel", kernel,
               "-append", "ouros.startup=monitor ouros.cache=wb-user", "-global", "virtio-mmio.force-legacy=false",
               "-drive", f"file={disk},if=none,format=raw,id=boot,readonly=on", "-device", "virtio-blk-device,drive=boot",
               "-device", "virtio-rng-device", "-netdev", f"user,id=lan,hostfwd=tcp:127.0.0.1:{port}-:7007",
               "-device", "virtio-net-device,netdev=lan"]
    with Guest(qemu, kernel, disk, 0, log, command=command) as guest:
        guest.wait("Kernel monitor ready")
        guest.expect("storageinit", r"/boot: FAT32 read-only")
        guest.expect("irqinit", "GICv2 initialization: ok")
        guest.expect("timerstart", "Periodic physical timer started")
        if check_locks:
            guest.send("iolockcheck")
            guest.wait("Lock diagnostic: I/O inversion held=socket queue requested=VFS cursor")
            guest.wait("PASS: I/O lock inversion and blocking context diagnosed")
            guest.expect("lockdepcheck", "PASS: lock dependency cycle detected")
        guest.expect("rngtest", "PASS: virtio-rng supplied an entropy sample")
        guest.expect("appterm 5 /boot/TMRCHK.ELF notify", "PASS: timer alarm interrupts sleep")
        guest.wait("App resources restored")
        baseline = guest.expect("meminfo", r"managed_pages=\d+ free_pages=\d+ allocated_pages=\d+")[0]
        guest.expect("appterm 5 /boot/WORKIO.ELF m", "PASS: mapped the executing immutable ELF")
        guest.wait("App resources restored")
        before = guest.expect("fileinfo", r"Boot file cache hits=([1-9]\d*) fills=([1-9]\d*)")
        guest.expect("appterm 5 /boot/WORKIO.ELF m", "PASS: mapped the executing immutable ELF")
        guest.wait("App resources restored")
        after = guest.expect("fileinfo", r"Boot file cache hits=([1-9]\d*) fills=([1-9]\d*)")
        if int(after[1]) <= int(before[1]) or after[2] != before[2]:
            raise RuntimeError("Repeated ELF load and mapping did not reuse the boot file cache")
        guest.expect("appterm 5 /boot/WORKIO.ELF g", "PASS: masked, nested and timer signals used a guarded alternate stack")
        guest.wait("App resources restored")
        guest.expect("appterm 5 /boot/WORKIO.ELF f", r"state=faulted code=125")
        guest.wait("App resources restored")
        # Exercise the transport after timer start so its persistent IRQ
        # claim is already present in the resource baseline.
        guest.expect("storagetest", "PASS: read-only storage", 60)
        claims = guest.expect("resinfo", r"Resource claims: (\d+)/16")[1]
        guest.expect("smpstart", "Secondary CPUs online=3")
        guest.expect("smpirq on", "Secondary SGI routes ready")
        guest.expect("appsmpshell", "OurOS EL0 shell")
        guest.app("run -t 5 /boot/WORKIO.ELF s", "PASS: worker stream waited for cross-lane data, peer close and descriptor replacement")
        guest.send("exit")
        guest.wait(r"Worker I/O scheduler broker_svc=\d+ pipe_parks=\d+ stream_parks=[1-9]\d*")
        guest.expect("qnet static 10.0.2.15", "static /24 started")
        guest.expect("storagetest", "PASS: read-only storage", 60)
        for _ in range(40):
            if guest.expect("qnet", r"virtio-net (ready|down) address=")[1] == "ready":
                break
            time.sleep(0.5)
        else:
            raise RuntimeError("VirtIO-net did not reach the ready state")
        guest.expect("appsmpshell", "OurOS EL0 shell")
        guest.send("run -t 15 /boot/WORKIO.ELF")
        ready = guest.wait(r"Worker I/O fixture listening\.|^child exit=(\d+)$", 25)
        status = ready
        if ready[1] is None:
            with socket.create_connection(("127.0.0.1", port),timeout=5) as stream:
                stream.sendall(b"p")
                status = guest.wait(r"^child exit=(\d+)$", 25)
        if status[1] != "0":
            raise RuntimeError("Worker I/O fixture failed\n" + "\n".join(guest.lines[-12:]))
        stats = {(kind, int(cpu)) for line in guest.lines
                 for kind, cpu in re.findall(r"(Local|Broker) +stat 128 cpu=(\d) us=\d+", line)}
        if stats != {(kind, cpu) for kind in ("Local", "Broker") for cpu in range(4)}:
            raise RuntimeError("Missing local and brokered stat measurements from four CPUs")
        guest.send("exit")
        masks = guest.wait(r"worker_svc_mask=0x([0-9a-f]+) worker_local_mask=0x([0-9a-f]+)")
        if int(masks[1],16)&0x100!=0x100:
            raise RuntimeError("No credential queries completed on a secondary CPU")
        if int(masks[2],16)&0x60000!=0x60000:
            raise RuntimeError("No namespace syscalls ran on a secondary CPU")
        lanes = guest.wait(r"Run queues .* dispatches=(\d+)/(\d+)/(\d+)/(\d+)")
        if sum(int(count)>0 for count in lanes.groups()[1:])<2:
            raise RuntimeError("Mixed I/O used fewer than two worker lanes")
        guest.wait(r"Worker I/O scheduler broker_svc=[1-9]\d* pipe_parks=\d+ stream_parks=\d+ "
                   r"dispatch_samples=[1-9]\d* mean_us=\d+ max_us=\d+ wake_samples=[1-9]\d* mean_us=\d+ max_us=\d+")
        guest.send("smpio")
        for kind in ("block", "network"):
            match = guest.wait(rf"VirtIO worker batches {kind} cpu1=(\d+) cpu2=(\d+) cpu3=(\d+)")
            counts = tuple(map(int, match.groups()))
            if (kind == "block" and not all(counts)) or not any(counts):
                raise RuntimeError(f"Insufficient {kind} completion dispatch to workers")
        guest.wait(r"VirtIO worker peak ticks=([1-9]\d*) counter_hz=\d+")
        unexpected = [line for line in guest.lines if "Lock diagnostic:" in line and
                      not (check_locks and ("held=socket queue requested=VFS cursor" in line or
                                           "blocking with an IRQ-safe lock held" in line))]
        if unexpected:
            raise RuntimeError(f"Unexpected lock diagnostic: {unexpected}")
        if check_locks:
            guest.expect("lockdep", r"Lock dependency cycles=0 overflows=0")
        guest.expect("qnet down", "virtio-net stopped")
        guest.expect("smppark", "Secondary CPUs parked=3")
        guest.expect("smpstart", "Secondary CPUs online=3")
        guest.expect("smpirq off", "Secondary SGI routes released")
        guest.expect("smpstop", "Secondary CPU stacks released")
        guest.expect("fileinfo", "Open files: 0/16")
        guest.expect("meminfo", re.escape(baseline))
        guest.expect("resinfo", rf"Resource claims: {re.escape(claims)}/16")
        guest.poweroff()
    print("PASS: worker RAMFS mutations, descriptor generation waits, VirtIO completion dispatch and timer budget.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--check-locks", action="store_true")
    args = parser.parse_args()
    output = ROOT / "build/handoff-test"
    with TemporaryDirectory(dir=output) as temp:
        disk = Path(temp) / "worker-io.img"
        make_disk(args.image, disk, Path(temp))
        run(args.kernel, disk, output / ("worker-io-debug.log" if args.check_locks else "worker-io.log"), args.check_locks)
