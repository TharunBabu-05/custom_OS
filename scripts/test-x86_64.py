"""Verify the x86 kernel image and package the direct-boot artifacts."""
import argparse
from pathlib import Path
import runpy
import shutil
import socket
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def shell_command(guest, command, timeout=45):
    """Run a quiet shell builtin and wait until the next prompt reads from UART."""
    guest.check(command, command, timeout)
    guest.check("", "user:/$", timeout)
    if any("shell: " in line or "Invalid arguments:" in line for line in list(guest.recent)[-3:]):
        raise RuntimeError(f"Command {command!r} failed:\n" + "\n".join(guest.recent))


def boot(image, disk, check="readonly"):
    with socket.socket() as network:
        network.bind(("127.0.0.1", 0))
        network.listen(1)
        network.settimeout(30)
        boot_with_network(image, disk, network, check)


def boot_with_network(image, disk, network, check):
    qemu = ROOT / ".dist/qemu/qemu-system-x86_64.exe"
    console = runpy.run_path(str(Path(__file__).with_name("test-qemu-diagnostics.py")))["Console"]
    command = [
        qemu, "-machine", "pc,accel=tcg", "-cpu", "qemu64", "-smp", "4", "-m", "128",
        "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-drive", f"file={disk},if=none,format=raw,id=boot,readonly={'on' if check == 'readonly' else 'off'}",
        "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
        "-netdev", f"socket,id=lan,connect=127.0.0.1:{network.getsockname()[1]}",
        "-device", "virtio-net-pci,netdev=lan,disable-modern=on,vectors=0,mac=52:54:00:12:34:56",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-kernel", image,
    ]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        guest = None
        try:
            guest = console(process)
            for marker in ("Multiboot1 handoff", "four-level paging", "IOAPIC UART IRQ and local APIC timer",
                           "INIT-SIPI-SIPI secondary CPUs",
                           "AP workers handled IPI-dispatched jobs",
                           "shared buddy PMM, slab heap, and RAMFS", "VirtIO block and shared FAT32 mounted",
                           "persistent /data: " + ("unavailable" if check == "readonly" else "writable"),
                           "VirtIO-net ready at 192.0.2.2/24",
                           "Hello from an OurOS EL0 application.", "Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection",
                           "OurOS EL0 shell."):
                print(guest.wait(marker, 45))
            with network.accept()[0] as peer:
                peer.settimeout(20)
                verify = runpy.run_path(str(Path(__file__).with_name("test-riscv64.py")))["net_check"]
                verify(peer,"x86_64")
            guest.check("echo x86-shell-ok", "echo x86-shell-ok", 45)
            if guest.wait("x86-shell-ok", 45) != "x86-shell-ok":
                raise RuntimeError("Unexpected shell echo output")
            print(guest.check("run /boot/FORKCHK.ELF", "PASS: x86_64 fork resumed a child", 45))
            print(guest.wait("PASS: x86_64 exec replaced a child image", 45))
            guest.wait("child exit=0", 45)
            if check == "write":
                shell_command(guest, "mkdir /data/x64")
                shell_command(guest, "write /data/x64/source persisted-x86")
                shell_command(guest, "mv /data/x64/source /data/x64/saved")
                shell_command(guest, "sync")
            if check != "readonly":
                guest.check("cat /data/x64/saved", "cat /data/x64/saved", 45)
                if guest.wait("persisted-x86", 45) != "persisted-x86":
                    raise RuntimeError("Unexpected persistent file contents")
                print("PASS: x86_64 VirtIO writes and flush preserved /data contents.")
            print(guest.check("exit", "interactive shell exited cleanly", 45))
            if process.wait(timeout=30) != 33:
                raise RuntimeError(f"x86_64 boot failed with status {process.returncode}")
        except Exception:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)
            err = process.stderr.read() if process.stderr else b""
            lines = "\n".join(guest.recent) if guest else ""
            if lines:
                print(f"Recent x86_64 console output ({check}):\n{lines}", file=sys.stderr)
            if err:
                print(f"QEMU stderr ({check}):\n{err.decode(errors='replace')}", file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=30)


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
        with tempfile.TemporaryDirectory(dir=disk.parent,prefix="x86-storage-") as temp:
            scratch = Path(temp) / "persistence.img"
            shutil.copyfile(disk, scratch)
            boot(args.image, scratch, "write")
            boot(args.image, scratch, "reopen")
    if args.archive:
        tools["archive_image"](args.archive, [args.image, disk, args.image.with_name("kernel.elf"),
                                             args.image.with_name("libuos.a"), *args.apps])
        args.image.unlink()
        disk.unlink()
