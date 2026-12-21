"""Verify RTC and SNTP boot policy and OurFS v7 firewall persistence."""

import argparse
from contextlib import contextmanager
from pathlib import Path
import runpy
import socket
import struct
import tempfile
from threading import Thread
import time

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"


@contextmanager
def time_peer():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
        server.bind(("127.0.0.1", 0))
        server.settimeout(0.2)
        stamp = struct.pack("!II", 3944678400, 0)  # 2025-01-01T00:00:00Z
        running = True

        def serve():
            while running:
                try:
                    request, peer = server.recvfrom(512)
                except TimeoutError:
                    continue
                if len(request) == 48 and request[0] == 0x23:
                    reply = b"\x24\x01" + bytes(22) + request[40:48] + stamp + stamp
                    server.sendto(reply, peer)

        worker = Thread(target=serve, daemon=True)
        worker.start()
        try:
            yield server.getsockname()[1]
        finally:
            running = False
            worker.join(2)


def links(guest, *, dhcp=False):
    if dhcp:
        guest.expect("qnet up", "virtio-net DHCP started")
    else:
        guest.expect("qnet static 10.0.2.15", "virtio-net static /24 started")
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        state = guest.expect("qnet", r"virtio-net (ready|down) address=(\S+)")
        if state[1] == "ready":
            if state[2] != "10.0.2.15":
                raise RuntimeError(f"Unexpected primary address. See {guest.log}")
            return
        time.sleep(0.4)
    raise RuntimeError(f"Test interface did not come up. See {guest.log}")


def elapsed(guest):
    return int(guest.expect("timerinfo", r"elapsed_periods=(\d+)")[1])


def enumerate_ecm(output):
    command = [QEMU, "-M", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
               "-m", "128", "-display", "none", "-monitor", "none", "-serial", "stdio",
               "-kernel", KERNEL, "-append", "ouros.startup=monitor", "-device", "qemu-xhci,id=xhci,p3=0",
               "-netdev", "user,id=ecm", "-device", "usb-net,bus=xhci.0,netdev=ecm,msos-desc=off"]
    with GUEST(QEMU, KERNEL, None, 0, output / "usb-ecm.log", command=command, serial_socket=True) as guest:
        guest.wait("Kernel monitor ready")
        guest.expect("usbenum", r"USB CDC ECM control=0 data=1 alt=1 .* max_segment=1514 mac=validated")
    print("PASS: QEMU USB Ethernet ECM configuration and MAC enumeration.")


def verify(disk, output):
    with time_peer() as port:
        with GUEST(QEMU, KERNEL, disk, 0, output / "rtc-unavailable.log", serial_socket=True,
                   append="ouros.startup=monitor ouros.clock=rtc",
                   network_args=["-rtc", "base=1999-01-01T00:00:00"]) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            assert any("Boot RTC unavailable" in row for row in guest.lines), guest.log
            guest.expect("utc", "UTC unset")
            guest.expect("radio status", "No Wi-Fi backend on this platform")
            guest.expect(f"ntpdate 10.0.2.2 {port}", "SNTP requires an active network session")
            links(guest, dhcp=True)
            guest.expect(f"ntpdate 10.0.2.2 {port}", "SNTP UTC synchronized")
            guest.expect("utc", r"^UTC 2025-01-01T00:\d\d:\d\dZ source=sntp")
            guest.send("write /data/suspend-proof retained")
            guest.expect("cat /data/suspend-proof", "retained")
            guest.expect("suspend 1", "Cooperative resume: timer wake")
            guest.expect("cat /data/suspend-proof", "retained")
            guest.expect("utc clear", "UTC cleared")
            guest.expect(f"ntpdate 10.0.2.2 {port}", "SNTP UTC synchronized")
            guest.expect("qnet down", "virtio-net stopped")
            guest.monitor_app("appexec /boot/FW.ELF profile deny")
            guest.monitor_app("appexec /boot/FW.ELF service secondary in 4 http 7018")
            guest.expect("netguard save", "Network policy saved")
            guest.poweroff()
        with GUEST(QEMU, KERNEL, disk, 0, output / "rtc-and-policy.log", serial_socket=True,
                   append="ouros.startup=monitor ouros.clock=rtc",
                   network_args=["-rtc", "base=2026-01-01T00:00:00"]) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            assert any("Saved network policy applied" in row for row in guest.lines), guest.log
            guest.expect("cat /data/suspend-proof", "retained")
            guest.expect("utc", r"^UTC 2026-01-01T00:\d\d:\d\dZ source=rtc")
            guest.send("appexec /boot/FW.ELF list")
            guest.wait(r"^in policy=drop")
            guest.wait(r"^out policy=drop")
            guest.wait(r"^1 in allow IPv4 proto=6 iface=secondary .* ports=0,7018")
            guest.wait(r"App resources restored")
            guest.monitor_app("appexec /boot/FW.ELF clear")
            links(guest)
            before = elapsed(guest)
            guest.expect(f"ntpdate 10.0.2.2 {port}", "UTC would move backward")
            guest.expect("utc", r"^UTC 2026-01-01T\S+ source=rtc")
            guest.expect("utc clear", "UTC cleared")
            guest.expect(f"ntpdate 10.0.2.2 {port}", "SNTP UTC synchronized")
            guest.expect("utc", r"^UTC 2025-01-01T\S+ source=sntp")
            assert elapsed(guest) > before, guest.log
            guest.expect("timertest", "PASS: periodic timer IRQs delivered")
            guest.poweroff()
    print("PASS: RTC fallback, controlled SNTP, monotonic timer and firewall policy across clean reboot.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "build/network-boot")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    enumerate_ecm(output)
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        disk = Path(temporary) / "policy.img"
        FORMAT(args.image, disk, 32)
        verify(disk, output)
