import runpy
from pathlib import Path
import unittest

verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/pi5-release-proof.py"))["verify"]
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
