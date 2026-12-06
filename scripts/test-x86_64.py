"""Verify the x86 kernel image and package the direct-boot artifacts."""
import argparse
from pathlib import Path
import runpy
import socket
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def boot(image, disk):
    with socket.socket() as network:
        network.bind(("127.0.0.1", 0))
        network.listen(1)
        network.settimeout(10)
        boot_with_network(image, disk, network)


def boot_with_network(image, disk, network):
    qemu = ROOT / ".dist/qemu/qemu-system-x86_64.exe"
    console = runpy.run_path(str(Path(__file__).with_name("test-qemu-diagnostics.py")))["Console"]
    command = [
        qemu, "-machine", "pc,accel=tcg", "-cpu", "qemu64", "-smp", "4", "-m", "128",
        "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-drive", f"file={disk},if=none,format=raw,id=boot,readonly=on",
        "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
        "-netdev", f"socket,id=lan,connect=127.0.0.1:{network.getsockname()[1]}",
        "-device", "virtio-net-pci,netdev=lan,disable-modern=on,vectors=0,mac=52:54:00:12:34:56",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-kernel", image,
    ]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            guest = console(process)
            for marker in ("Multiboot1 handoff", "four-level paging", "IOAPIC UART IRQ and local APIC timer",
                           "INIT-SIPI-SIPI secondary CPUs",
                           "shared buddy PMM, slab heap, and RAMFS", "VirtIO block and shared FAT32 mounted",
                           "VirtIO-net ready at 192.0.2.2/24",
                           "Hello from an OurOS EL0 application.", "Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection",
                           "OurOS EL0 shell."):
                print(guest.wait(marker, 15))
            with network.accept()[0] as peer:
                peer.settimeout(6)
                verify = runpy.run_path(str(Path(__file__).with_name("test-riscv64.py")))["net_check"]
                verify(peer,"x86_64")
            guest.check("echo x86-shell-ok", "echo x86-shell-ok")
            if guest.wait("x86-shell-ok") != "x86-shell-ok":
                raise RuntimeError("Unexpected shell echo output")
            print(guest.check("exit", "interactive shell exited cleanly"))
            if process.wait(timeout=10) != 33:
                raise RuntimeError(f"x86_64 boot failed with status {process.returncode}")
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("data", type=Path)
    parser.add_argument("apps", nargs="+", type=Path)
    parser.add_argument("--test", action="store_true")
    parser.add_argument("--archive", type=Path)
    args = parser.parse_args()
    tools = runpy.run_path(str(Path(__file__).with_name("image-riscv64.py")))
    disk = args.image.with_name("OurOS-QEMU-x86_64-root.img")
    tools["write_disk"](disk, args.data, args.apps, b"OUROSX64   ")
    if args.test:
        boot(args.image, disk)
    if args.archive:
        tools["archive_image"](args.archive, [args.image, disk, args.image.with_name("kernel.elf"),
                                             args.image.with_name("libuos.a"), *args.apps])
        args.image.unlink()
        disk.unlink()
