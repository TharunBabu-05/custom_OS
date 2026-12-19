"""Exercise resumable setup using serial and an emulated display keyboard."""

import argparse
from pathlib import Path
import runpy
import socket
import tempfile
import time
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
Devices = runpy.run_path(str(ROOT / "scripts/test-qemu-devices.py"))["Guest"]
format_disk = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]


def run(image, kernel, output):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        disk = Path(raw).resolve() / "setup.img"
        format_disk(image, disk, 64, data_mib=16, large_index=True)
        qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        args = ["-device", "ramfb", "-device", "virtio-keyboard-device",
                "-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off"]

        def boot(name, menu=False):
            startup = "shell" if menu else "monitor"
            return RELEASE["ReleaseGuest"](qemu, kernel, disk, 0, output / f"{name}.log",
                                          serial_socket=True, virtio_storage=True,
                                          append=f"ouros.startup={startup} ouros.ramfb=1280x800",
                                          network_args=args)

        with boot("setup-account", menu=True) as guest:
            guest.wait("Boot menu: .*4 first-boot setup")
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer, peer.makefile("rwb", buffering=0) as qmp:
                control = SimpleNamespace(qmp=qmp)
                qmp.readline()
                Devices.rpc(control, "qmp_capabilities")
                Devices.rpc(control, "input-send-event",
                            events=[Devices.key_event("4", True), Devices.key_event("4", False)])
            guest.wait("First boot. Enter an account name:")
            guest.send("preview")
            time.sleep(0.5)
            guest.send("setup-fixture")
            time.sleep(0.5)
            guest.expect("setup-fixture", "Setup network.")
            guest.process.kill()
        with boot("setup-resume") as guest:
            guest.boot(data_expected="/data: OurFS v7", enable_v7=False)
            guest.expect("setup", "Setup network.")
            guest.expect("qemu", "Connect now?")
            guest.expect("y", "Enter d for desktop login")
            guest.send("d")
            time.sleep(0.5)
            guest.expect("setup-fixture", "Desktop account authenticated.")
            guest.wait("OurOS EL0 shell")
            guest.expect("pwd", "^/data/home/preview$")
            for index in range(2,5):
                guest.expect("exit", rf"\[OurOS VT {index}\]")
            guest.expect("exit", "App resources restored")
            guest.expect("netprofile show", "^Network profile: qemu$")
            guest.expect("setup", "Setup is complete")
            guest.poweroff()
        with boot("setup-complete") as guest:
            guest.boot(data_expected="/data: OurFS v7", enable_v7=False)
            guest.expect("setup", "Setup is complete")
            guest.expect("netprofile show", "^Network profile: qemu$")
            guest.poweroff()
    print("PASS: setup keyboard entry, serial resume, saved network and authenticated desktop.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/handoff-test/first-boot")
    args = parser.parse_args()
    run(args.image.resolve(), args.kernel.resolve(), args.output.resolve())
