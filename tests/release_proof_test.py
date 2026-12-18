import hashlib
import runpy
from pathlib import Path
import unittest

checker = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/pi5-release-proof.py"))
verify, lifecycle = checker["verify"], checker["verify_lifecycle"]
bind_uart = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/pi5-acceptance.py"))["bind_uart"]
HASH = "1" * 64
RELEASE = {"target": "pi5", "source": {"revision": "a" * 40, "working_tree_modified": True},
           "boot_kernels": {"1": HASH, "4": HASH}}
CAPTURE = f"""OurOS: AArch64 kernel booted
Build commit=aaaaaaaaaaaa-dirty
Board=rpi5-header entered EL2 running EL1
> bootslot
Firmware boot partition=4 tryboot=1
Mounted /boot partition=4 source=firmware
> fileinfo
Open files: 0/16
> resinfo
Resource claims: 8/16
> datacheck
PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.
> cat /data/acceptance.txt
sentinel
> storagetest
PASS: read-only storage sectors=512
> pantest
PASS: PAN blocks EL1 reads and writes
> usbkbd
USB keyboard console=active port=2
> usbkbd
USB keyboard console=waiting on storage controller USB2 root port
> usbkbd
USB keyboard console=active port=2
> echo usb-keyboard-reconnected
usb-keyboard-reconnected
> appshell
OurOS EL0 shell
user:/$ sha256 /boot/OUROS.IMG {HASH}
{HASH}  /boot/OUROS.IMG
user:/$ exit
EL0 processes: cleanup=restored
App resources restored; monitor ready.
> fileinfo
Open files: 0/16
> resinfo
Resource claims: 8/16
> datacheck
PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.
> cat /data/acceptance.txt
sentinel
> """


class ReleaseProofTest(unittest.TestCase):
    def test_physical_capture_binds_board_slot_and_kernel(self):
        capture = ("0.10 MESS: board: boardrev d04171 otp d04171\n" +
                   CAPTURE.replace("> bootslot", "Firmware boot source: USB mass storage.\n> bootslot"))
        self.assertEqual(bind_uart(capture, RELEASE, "d04171", 1),
                         [{"partition": "4", "kernel_sha256": HASH}])
        for changed in (capture.replace(HASH, "2"*64),
                        capture.replace("boardrev d04171", "boardrev c04171"),
                        capture.replace("source=firmware", "source=qemu-override"),
                        capture.replace("Firmware boot source: USB mass storage.", "")):
            with self.assertRaises(ValueError):
                bind_uart(changed, RELEASE, "d04171", 1)

    def test_complete(self):
        self.assertEqual(verify(CAPTURE, RELEASE, "B", "1", "sentinel"), HASH)

    def test_mismatched_or_incomplete(self):
        for old, new in (
            ("aaaaaaaaaaaa-dirty", "aaaaaaaaaaaa"),
            ("partition=4 tryboot=1", "partition=4 tryboot=0"),
            ("partition=4 source=firmware", "partition=1 source=firmware"),
            ("USB keyboard console=waiting", "USB keyboard console=inactive"),
            ("PASS: PAN", "FAIL: PAN"),
            ("cleanup=restored", "cleanup=failed"),
            (f"{HASH}  /boot", f"{'f' * 64}  /boot"),
        ):
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify(CAPTURE.replace(old, new), RELEASE, "B", "1", "sentinel")
        for old, new in (("Resource claims: 8/16", "Resource claims: 9/16"),
                         ("\nsentinel\n", "\nchanged\n")):
            first, tail = CAPTURE.rsplit(old, 1)
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify(first+new+tail, RELEASE, "B", "1", "sentinel")

    def test_release_lifecycle_needs_each_firmware_transition_and_sentinel(self):
        sentinel = hashlib.sha256(b"sentinel\n").hexdigest()

        def boot(partition, tryboot, status):
            return (f"OurOS: AArch64 kernel booted\nBuild commit=aaaaaaa-dirty\n"
                    f"Board=rpi5-header entered EL2 running EL1\nFirmware boot source: USB mass storage.\n"
                    f"> bootslot\nFirmware boot partition={partition} tryboot={tryboot}\n"
                    f"Mounted /boot partition={partition} source=firmware\n> osstatus\nOS slots: state={status}\n"
                    f"> datacheck\nPASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.\n"
                    f"> appshell\nuser:/$ sha256 /boot/OUROS.IMG {HASH}\n{HASH}  /boot/OUROS.IMG\n"
                    f"user:/$ sha256 /data/acceptance.txt {sentinel}\n{sentinel}  /data/acceptance.txt\n"
                    "user:/$ exit\nEL0 processes: cleanup=restored\n")

        def upgrade(seq, active, pending):
            return (f"> osupgrade boot /exchange/REL{seq}.ORB\nOS slots: state=trial active={active} "
                    f"gen=3 pending={pending} attempts=1 staged_seq={seq}\n")

        reboot = "\nReboot: storage synchronized and idle.\n> RP1_UART 0000001c00030000\n"
        capture = (boot(1, 0, "steady active=A active_seq=1") + upgrade(2, "A", "B") + "> reboot tryboot" + reboot +
                   boot(4, 1, "trial active=A active_seq=1 gen=5 pending=B attempts=0 staged_seq=2") +
                   "> appterm 10 /boot/HELLO.ELF\nHello from an OurOS EL0 application.\nprocess=0 state=exited code=0\n"
                   "> oscommit boot\nOS boot slot committed: OS slots: state=steady active=B active_seq=2\n"
                   "> reboot" + reboot +
                   boot(4, 0, "steady active=B active_seq=2") + upgrade(3, "B", "A") + "> reboot tryboot" + reboot +
                   boot(1, 1, "trial active=B active_seq=2 gen=11 pending=A attempts=0 staged_seq=3") +
                   "> sync\nData cache flushed.\n> watchdog arm 10000\nWatchdog armed.\n> RP1_UART 0000001c00030000\n" +
                   boot(4, 0, "recovered active=B active_seq=2"))
        self.assertEqual(lifecycle(capture, RELEASE, "sentinel"), sentinel)
        stamped = capture.replace("OurOS: AArch64 kernel booted",
                                  "\n0.10 MESS: board: boardrev d04171 otp d04171\nOurOS: AArch64 kernel booted")
        self.assertEqual([item["partition"] for item in bind_uart(stamped, RELEASE, "d04171", 5)],
                         ["1", "4", "4", "1", "4"])
        for old, new in (("state=recovered", "state=steady"), (" source=firmware", " source=qemu-override"),
                         ("Watchdog armed.\n", "Watchdog armed.\n> reboot\n"),
                         (f"{sentinel}  /data/", f"{HASH}  /data/"), ("staged_seq=3", "staged_seq=2")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                lifecycle(capture.replace(old, new, 1), RELEASE, "sentinel")
