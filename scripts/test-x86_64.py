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


def boot(image, disk, check="readonly", firmware=()):
    with socket.socket() as network:
        network.bind(("127.0.0.1", 0))
        network.listen(1)
        network.settimeout(30)
        boot_with_network(image, disk, network, check, firmware)


def boot_with_network(image, disk, network, check, firmware):
    qemu = ROOT / ".dist/qemu/qemu-system-x86_64.exe"
    console = runpy.run_path(str(Path(__file__).with_name("test-qemu-diagnostics.py")))["Console"]
    command = [
        qemu, "-machine", "pc,accel=tcg", "-cpu", "qemu64", "-smp", "4", "-m", "256" if firmware else "128",
        "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-drive", f"file={disk},if=none,format=raw,id=boot,readonly={'on' if check in ('readonly', 'v7-readonly') else 'off'}",
        "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
        "-netdev", f"socket,id=lan,connect=127.0.0.1:{network.getsockname()[1]}",
        "-device", "virtio-net-pci,netdev=lan,disable-modern=on,vectors=0,mac=52:54:00:12:34:56",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
    ]
    command += list(firmware) if firmware else ["-kernel", image]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        guest = None
        try:
            guest = console(process)
            mode = {"readonly": "unavailable", "v7-readonly": "OurFS v7 read-only",
                    "v7-write": "OurFS v7 writable", "v7-reopen": "OurFS v7 writable"}.get(check, "writable")
            handoff = ("UEFI handoff: ExitBootServices and memory map verified", "UEFI GOP framebuffer handed off") \
                if firmware else ("Multiboot1 handoff",)
            for marker in (*handoff, "four-level paging", "IOAPIC UART IRQ and local APIC timer",
                           "INIT-SIPI-SIPI secondary CPUs",
                           "AP workers handled IPI-dispatched jobs",
                           "shared buddy PMM, slab heap, and RAMFS", "VirtIO block and shared FAT32 mounted",
                           "persistent /data: " + mode,
                           "VirtIO-net ready at 192.0.2.2/24",
                           "Hello from an OurOS EL0 application.", "Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection",
                           "OurOS EL0 shell."):
                print(guest.wait(marker, 45))
            replay = "PASS: x86_64 replayed the OurFS v7 redo journal."
            if (replay in guest.recent) != (check == "v7-write"):
                raise RuntimeError("Unexpected v7 journal replay state")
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
            if check in ("write", "reopen"):
                guest.check("cat /data/x64/saved", "cat /data/x64/saved", 45)
                if guest.wait("persisted-x86", 45) != "persisted-x86":
                    raise RuntimeError("Unexpected persistent file contents")
                print("PASS: x86_64 VirtIO writes and flush preserved /data contents.")
            if check.startswith("v7-"):
                if check != "v7-reopen":
                    guest.check("cat /data/docs/replay.txt", "v7-replayed-payload")
                if check == "v7-write":
                    for command in ("reflink /data/docs/replay.txt /data/clone",
                                    "snapshot /data/docs /data/checkpoint",
                                    "write /data/docs/replay.txt edited",
                                    "mv /data/docs/replay.txt /data/updated", "rmdir /data/docs", "sync"):
                        shell_command(guest, command)
                if check in ("v7-write", "v7-reopen"):
                    for path, payload in (("clone", "v7-replayed-payload"),
                                          ("checkpoint/replay.txt", "v7-replayed-payload"), ("updated", "edited")):
                        guest.check(f"cat /data/{path}", f"cat /data/{path}")
                        if guest.wait(payload) != payload:
                            raise RuntimeError(f"Unexpected OurFS v7 file contents for {path}")
                    print("PASS: x86_64 OurFS v7 clone and snapshot retained the original data.")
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
    parser.add_argument("--efi", type=Path, required=True)
    args = parser.parse_args()
    tools = runpy.run_path(str(Path(__file__).with_name("image-riscv64.py")))
    disk = args.image.with_name("OurOS-QEMU-x86_64-root.img")
    tools["write_disk"](disk, args.data, args.apps, b"OUROSX64   ", args.efi)
    v7_disk = args.image.with_name("OurOS-QEMU-x86_64-v7.img")
    fixture = runpy.run_path(str(Path(__file__).with_name("test-ourfs-v7-qemu.py")))["fixture"]
    fixture(disk, v7_disk, checked=True, pending=False)
    if args.test:
        boot(args.image, disk)
        with tempfile.TemporaryDirectory(dir=disk.parent,prefix="x86-storage-") as temp:
            scratch = Path(temp) / "persistence.img"
            shutil.copyfile(disk, scratch)
            boot(args.image, scratch, "write")
            boot(args.image, scratch, "reopen")
            boot(args.image, v7_disk, "v7-readonly")
            fixture(disk, scratch, checked=True)
            boot(args.image, scratch, "v7-write")
            boot(args.image, scratch, "v7-reopen")
            code = ROOT / ".dist/qemu/share/edk2-x86_64-code.fd"
            variables = Path(temp) / "vars.fd"
            shutil.copyfile(code.with_name("edk2-i386-vars.fd"), variables)
            firmware = ("-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={code}",
                        "-drive", f"if=pflash,unit=1,format=raw,file={variables}",
                        "-boot", "order=c")
            boot(args.image, disk, "uefi", firmware)
    if args.archive:
        tools["archive_image"](args.archive, [args.image, disk, v7_disk, args.efi, args.image.with_name("kernel.elf"),
                                             args.image.with_name("libuos.a"), *args.apps])
        args.image.unlink()
        disk.unlink()
        v7_disk.unlink()
