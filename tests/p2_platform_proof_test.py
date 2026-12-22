from ipaddress import IPv4Address
from pathlib import Path
import hashlib
import runpy
import unittest


checker = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/verify-p2-platform.py"))
BOOT = ("OurOS: AArch64 kernel booted\nBuild commit=1234567\n"
        "Board=rpi5-header entered EL2 running EL1\nFirmware boot source: USB mass storage.\n")
PEER = IPv4Address("203.0.113.2")
DIGEST = hashlib.sha256(bytes((i * 29 + 7) & 255 for i in range(4096))).hexdigest()


class PlatformProofTest(unittest.TestCase):
    def test_cut_requires_matching_reboot_and_replay(self):
        cut = BOOT + f"> sdcut\nCUT READY: sd sha256={DIGEST}\nCommitted journal flushed. Disconnect power now.\n"
        recovery = BOOT + f"> sdcut recover\nPASS: storage cut replayed sd sha256={DIGEST}\n"
        checker["storage"](cut, recovery, "sd")
        for wrong in (recovery.replace("1234567", "abcdef0"), recovery.replace("replayed", "retained"),
                      recovery.replace(DIGEST, "0" * 64), recovery + "FAIL: cleanup\n"):
            with self.assertRaises(ValueError):
                checker["storage"](cut, wrong, "sd")

    def test_route_result_needs_an_established_connection_before_cut(self):
        up = ("> ethlease\nEthernet DHCP state=bound result=0\n"
              "ACK address=192.0.2.2 server=192.0.2.1 lease_seconds=120\nLease active=yes\n")
        route = f"> netroute {PEER}\nIPv4 route interface={{}} source={{}} next_hop={{}} generation=2\n"
        wired = route.format("ethernet", "192.0.2.2", "192.0.2.1")
        wifi = route.format("wifi", "198.51.100.2", "198.51.100.1")
        tcp = f"> appterm 35 /boot/TCPCHK.ELF {PEER} 4041"
        echo = (tcp + f" half\nPASS: TCP echoed 16384 bytes. SHA-256 {DIGEST}\n"
                "PASS: TCP write half-close acknowledged.\nprocess=0 state=exited code=0\n")
        hold = (tcp + " hold\nTCP connected. Disconnect the wired link now.\n"
                "PASS: established TCP socket reported network down after link loss.\nprocess=0 state=exited code=0\n")
        uart = (BOOT + "> netinfo\nACK address=198.51.100.2 server=198.51.100.1 lease_seconds=120\n"
                "Session active=yes\nTCP sockets=0 enabled=yes\n" + up + wired +
                echo + hold + "> ethstatus\nEthernet state=waiting Mbps=0 losses=1\n" + wifi + echo + up + wired + echo)
        host = "".join(f"Waiting for {src} on {PEER}:4041\n"
                       "Client FIN received. Sent final reply and closed the server send side.\n"
                       f"Echoed 16384 bytes. SHA-256 {DIGEST}\n"
                       for src in ("192.0.2.2", "198.51.100.2", "192.0.2.2"))
        checker["routes"](uart, PEER, 4041, host)
        for wrong in (uart.replace(hold, ""), uart.replace("interface=wifi", "interface=ethernet"),
                      uart.removesuffix(echo), uart.replace("losses=1", "losses=0"),
                      uart.replace("198.51.100.1", str(PEER))):
            with self.assertRaises(ValueError):
                checker["routes"](wrong, PEER, 4041, host)
        with self.assertRaises(ValueError):
            checker["routes"](uart, PEER, 4041, host.replace("198.51.100.2", "192.0.2.2"))

    def test_hdmi_uart_checks_require_resolution_and_desktop(self):
        uart = (BOOT + "> fbinfo\nFramebuffer: firmware 1920x1080 xrgb8888\n"
                "> fbtest\nFramebuffer test drawn.\n> fbon\nOurOS HDMI console mirror on.\n"
                "> fbansi\n\x1b[91mRED\x1b[0m\x1b[2;1H\x1b[92mGREEN\x1b[0m\n> ls /boot\n" +
                "f 4096 APP.ELF\n" * 70 + "> echo HDMI-mirror-ok\nHDMI-mirror-ok\n"
                "> desktop on\nFramebuffer desktop active.\n> desktop stats\nDesktop frames=1 pixels=5 refresh_hz=30\n")
        checker["hdmi"](uart)
        with self.assertRaises(ValueError):
            checker["hdmi"](uart.replace("1920x1080", "800x600"))
        full = uart
        for command, label in (("usbkbd", "USB keyboard console="), ("usbmouse", "USB mouse=")):
            for state in ("active port=2", "waiting on USB2 root or hub port", "active port=2.3"):
                full += f"> {command}\n{label}{state}\n"
        full += ("> echo usb-keyboard-reconnected\nusb-keyboard-reconnected\n"
                 "> desktop stats\nDesktop frames=2 pixels=10 refresh_hz=30\n> desktop off\n"
                 "> datacheck\nPASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.\n")
        checker["hdmi"](full, require_input=True)
        with self.assertRaises(ValueError):
            checker["hdmi"](full.replace("frames=2", "frames=1"), require_input=True)

    def test_zero2w_uart_identity(self):
        uart = (BOOT.replace("rpi5-header", "rpi_zero2w") +
                "Kernel monitor ready\n/boot: FAT32 read-only\nHello from an OurOS EL0 application.\nApp resources restored\n")
        checker["zero2w"](uart)
        with self.assertRaises(ValueError):
            checker["zero2w"](uart.replace("rpi_zero2w", "qemu-virt"))

    def test_zero2w_data_requires_matching_boot_and_durable_readback(self):
        boot = BOOT.replace("rpi5-header", "rpi_zero2w")
        mount = "> datainit\n/data: OurFS v7 read-only; allocation blocks=16384 inodes=32\n"
        readback = ("> cat /data/zero2w.txt\nzero2w-persistent\n"
                    "> datacheck\nPASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.\n")
        first = (boot + "Kernel monitor ready\n/boot: FAT32 read-only\nHello from an OurOS EL0 application.\n"
                 "App resources restored\n" + mount + "> datawrite on\n/data: OurFS v7 writable\n"
                 "> write /data/zero2w.txt zero2w-persistent\n" + readback.replace("> datacheck", "> sync\nData cache flushed.\n> datacheck"))
        second = boot + mount + readback
        checker["zero2w"](first, second)
        for invalid in (second.replace("1234567", "7654321"), second.replace("zero2w-persistent", "lost")):
            with self.assertRaises(ValueError):
                checker["zero2w"](first, invalid)
        with self.assertRaises(ValueError):
            checker["zero2w"](first.replace("Data cache flushed.", "Data sync failed."), second)
