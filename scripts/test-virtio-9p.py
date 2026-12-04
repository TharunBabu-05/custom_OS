"""Check a live read-only directory export with a VirtFS-enabled QEMU."""

import argparse
from pathlib import Path
import runpy
import socket
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
Guest = runpy.run_path(str(ROOT / "scripts/test-qemu-devices.py"))["Guest"]


def verify(guest, message, image, transport):
    guest.wait("Kernel monitor ready", timeout=60)
    guest.send("9pmount wrong")
    guest.wait("9P transport unavailable or mount tag does not match.")
    guest.send("9pmount proof")
    guest.wait("9P mounted read-only at /mnt/host.")
    guest.wait(f"9P transport: modern {transport.upper()}.")
    guest.send("cat /proc/mounts")
    guest.wait("hostshare /mnt/host 9p ro")
    guest.send("ls /mnt/host")
    guest.wait("sub/")
    guest.send("cat /mnt/host/sub/message.txt")
    guest.wait("host-before-update", exact=True)
    message.write_text("host-after-update\n", encoding="ascii")
    guest.send("cat /mnt/host/sub/message.txt")
    guest.wait("host-after-update", exact=True)
    guest.send("write /mnt/host/sub/message.txt forbidden")
    guest.wait("read-only")
    if message.read_bytes() != b"host-after-update\n":
        raise RuntimeError("The read-only export changed on the host")
    if image:
        guest.send("storageinit")
        guest.wait("/boot: FAT32")
        guest.send("irqinit")
        guest.wait("GICv2 initialization: ok")
        guest.send("timerstart")
        guest.wait("Periodic physical timer started")
        guest.send("appshell")
        guest.wait("OurOS EL0 shell")
        guest.send("run /boot/CAT.ELF /mnt/host/sub/message.txt")
        guest.wait("host-after-update", exact=True)
        guest.wait("child exit=0")
        guest.send("exit")
        guest.wait("App resources restored")


def run(qemu, kernel, image, transport):
    supported = subprocess.check_output([qemu, "-device", "help"], text=True)
    expected_device = '"virtio-9p-pci"' if transport == "pci" else '"virtio-9p-device"'
    if expected_device not in supported:
        raise RuntimeError("This QEMU binary was built without the virtio-9p device")
    with tempfile.TemporaryDirectory(prefix="ouros-9p-") as scratch:
        export = Path(scratch) / "share"
        (export / "sub").mkdir(parents=True)
        message = export / "sub/message.txt"
        message.write_text("host-before-update\n", encoding="ascii")
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        arguments = [qemu, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76", "-m", "128",
                     "-display", "none", "-serial", "stdio", "-monitor", "none", "-net", "none",
                     "-kernel", str(kernel), "-append", "ouros.startup=monitor",
                     "-global", "virtio-mmio.force-legacy=false",
                     "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=on"]
        if image:
            arguments += ["-drive", f"file={image},if=none,format=raw,id=boot,readonly=on",
                          "-device", "virtio-blk-device,drive=boot"]
        if transport == "pci":
            arguments += ["-virtfs", f"local,path={export},security_model=none,readonly=on,mount_tag=proof"]
        else:
            arguments += ["-fsdev", f"local,id=share,path={export},security_model=none,readonly=on",
                          "-device", "virtio-9p-device,fsdev=share,mount_tag=proof"]
        with subprocess.Popen(arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
            try:
                for _ in range(100):
                    try:
                        connection = socket.create_connection(("127.0.0.1", port), timeout=3)
                        break
                    except ConnectionRefusedError:
                        if process.poll() is not None:
                            raise RuntimeError("QEMU stopped before opening QMP") from None
                        time.sleep(0.1)
                else:
                    raise RuntimeError("QEMU did not open QMP")
                with connection:
                    guest = Guest(process, connection)
                    verify(guest, message, image, transport)
                    guest.rpc("quit")
                    process.wait(timeout=5)
            finally:
                if process.poll() is None:
                    process.terminate()
    print("PASS: virtio-9p mount tag, nested listing, live read, host update and read-only export.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="qemu-system-aarch64")
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--image", type=Path, help="Also check EL0 file descriptors using this read-only boot image")
    parser.add_argument("--transport", choices=("pci", "mmio"), default="pci")
    args = parser.parse_args()
    run(args.qemu, args.kernel.resolve(strict=True), args.image.resolve(strict=True) if args.image else None, args.transport)
