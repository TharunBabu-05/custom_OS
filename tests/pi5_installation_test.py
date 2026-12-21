import copy
import hashlib
import json
import struct
from datetime import datetime, timedelta, timezone
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
INSTALL = runpy.run_path(str(ROOT / "scripts/install-pi5.py"))
UPGRADE = runpy.run_path(str(ROOT / "scripts/pi5-version-upgrade.py"))
DAILY = runpy.run_path(str(ROOT / "scripts/daily-use-acceptance.py"))


class InstallProofTest(unittest.TestCase):
    def test_target_selection(self):
        row = {"id": "test", "system": False, "bus": "USB", "sector": 512, "bytes": 4096}
        self.assertEqual(INSTALL["choose"]([row], "test", 4096), row)
        for rows in ([row, row], [dict(row, system=True)], [dict(row, bus="SATA")],
                     [dict(row, sector=4096)], [dict(row, bytes=512)]):
            with self.assertRaises(ValueError):
                INSTALL["choose"](rows, "test", 4096)

    def test_gpt_guard_and_verified_readback_publication(self):
        install = INSTALL["install"]
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            image = root / "signed.img"
            image.write_bytes(b"factory".ljust(1024, b"\0"))
            artifacts = [root / name for name in ("archive", "manifest", "signature", "key")]
            for artifact in artifacts:
                artifact.write_bytes(b"fixture")
            digest = hashlib.sha256(image.read_bytes()).hexdigest()
            release = {"disk": image.name, "payloads": {image.name: {"sha256": digest}}, "source": {}}
            target = root / "target.img"
            original = bytes(4096)
            identity = str(target.resolve())
            capture = root / "capture.img"

            def invoke(readback=capture):
                return install(*artifacts, [target], identity, identity, None,
                               apply=True, profile="x86_64", readback=readback)

            with patch.dict(install.__globals__, {
                    "authenticated_release": lambda *_: (release, image, "a"*64),
                    "release_layout": lambda *_: {},
                    "runpy": SimpleNamespace(run_path=lambda *_: {"verify_image": lambda *_: None})}):
                for offset in (512, len(original)-512):
                    changed = bytearray(original)
                    changed[offset:offset+8] = b"EFI PART"
                    target.write_bytes(changed)
                    with self.assertRaisesRegex(ValueError, "GPT header"):
                        invoke()
                    self.assertEqual(target.read_bytes(), changed)
                    self.assertFalse(capture.exists())
                target.write_bytes(original)
                with self.assertRaises(OSError):
                    invoke(root / "missing" / "capture.img")
                self.assertEqual(target.read_bytes(), original)
                self.assertEqual(invoke()["status"], "READBACK VERIFIED")
                self.assertEqual(capture.read_bytes(), image.read_bytes())
                self.assertEqual(target.read_bytes()[1024:], original[1024:])
                with self.assertRaisesRegex(ValueError, "already exists"):
                    invoke()
                self.assertEqual(capture.read_bytes(), image.read_bytes())

    def test_logical_manifest_and_slot_migration_validation(self):
        recovery = INSTALL["RECOVERY"]
        with tempfile.TemporaryDirectory() as raw:
            archive = Path(raw) / "logical.zip"
            records = b"D fixture\n"
            manifest = {"format": "OurFS-logical-v1", "bytes": len(records),
                        "records_sha256": hashlib.sha256(records).hexdigest()}
            for changes in ({}, {"bytes": True}, {"records_sha256": "wrong"}, {"bytes": 0}):
                with ZipFile(archive, "w") as zipped:
                    zipped.writestr("manifest.json", json.dumps(dict(manifest, **changes)))
                    zipped.writestr("files.v7", records)
                with ZipFile(archive) as zipped:
                    if changes:
                        with self.assertRaises(ValueError):
                            recovery["logical_members"](zipped)
                    else:
                        self.assertEqual(recovery["logical_members"](zipped)[0], manifest)
            state = bytearray(512)
            struct.pack_into("<8s10I", state, 0, b"OUROSBT1", 1, 0, 1, 1, 0, 0, 0, 1, 0, 0)
            state[480:] = hashlib.sha256(state[:480]).digest()
            self.assertEqual(recovery["decode_state"](state)["migration"], 0)
            state[112] = 3
            state[480:] = hashlib.sha256(state[:480]).digest()
            with self.assertRaises(ValueError):
                recovery["decode_state"](state)

    def test_two_version_captures_and_wrong_version(self):
        def release(revision, kernel):
            return {"source": {"revision": revision*40, "working_tree_modified": False},
                    "boot_kernels": {"1": kernel*64, "4": kernel*64}}
        old, new = release("a", "c"), release("b", "d")
        files = {"/data/app.elf": "e"*64, "/data/home/owner/document.txt": "f"*64}
        phases = ((old, 1, 0, "steady active=A active_seq=1", "stage"),
                  (new, 4, 1, "trial active=A active_seq=1 gen=3 pending=B attempts=0 staged_seq=2", "commit"),
                  (new, 4, 0, "steady active=B active_seq=2", "stage-failure"),
                  (old, 1, 1, "trial active=B active_seq=2 gen=7 pending=A attempts=0 staged_seq=3", "watchdog"),
                  (new, 4, 0, "recovered active=B active_seq=2", "recovered"))
        with tempfile.TemporaryDirectory() as temp:
            captures = []
            for index, (rel, partition, trial, state, phase) in enumerate(phases):
                digest = rel["boot_kernels"]["1"]
                lines = ["boardrev d04171", "OurOS: AArch64 kernel booted", "Build commit="+rel["source"]["revision"][:12],
                         "Board=rpi5-header entered EL2 running EL1", "Firmware boot source: USB mass storage.",
                         "> bootslot", f"Firmware boot partition={partition} tryboot={trial}",
                         f"Mounted /boot partition={partition} source=firmware", "> osstatus", "OS slots: state="+state,
                         "> datacheck", "PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.",
                         "> netprofile show", "Network profile: ethernet", "> appshell",
                         f"user:/$ sha256 /boot/OUROS.IMG {digest}", f"{digest}  /boot/OUROS.IMG", "user:/$ exit",
                         "cleanup=restored", "> appterm 120 /boot/LOGIN.ELF owner", "Authenticated session."]
                for name, value in files.items():
                    lines.extend([f"user:/$ sha256 {name} {value}", f"{value}  {name}"])
                lines.extend(["user:/$ run /data/app.elf", "child exit=0", "user:/$ exit", "cleanup=restored"])
                if phase in ("stage", "stage-failure"):
                    name, slot, seq = ("UPGRADE", "B", 2) if phase == "stage" else ("FAIL", "A", 3)
                    lines.extend([f"> osupgrade boot /exchange/{name}.ORB", f"pending={slot} attempts=1 staged_seq={seq}",
                                  "> reboot tryboot", "Reboot: storage synchronized and idle."])
                elif phase == "commit":
                    lines.extend(["> oscommit boot", "OS boot slot committed: OS slots: state=steady active=B active_seq=2",
                                  "> reboot", "Reboot: storage synchronized and idle."])
                elif phase == "watchdog":
                    lines.extend(["> sync", "Data cache flushed.", "> watchdog arm 10000", "Watchdog armed."])
                path = Path(temp) / f"boot-{index}.txt"
                path.write_text("\n".join(lines)+"\n", encoding="utf-8")
                captures.append(path)
            self.assertEqual(len(UPGRADE["verify"](captures, old, new, 1, "d04171", "owner", "ethernet", files)), 5)
            text = captures[1].read_text()
            captures[1].write_text(text.replace("Build commit="+"b"*12,"Build commit="+"a"*12))
            with self.assertRaises(ValueError):
                UPGRADE["verify"](captures, old, new, 1, "d04171", "owner", "ethernet", files)

    def test_duration_and_independent_operator(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            cases = {}
            for name in DAILY["CHECKS"]:
                (root/name).write_text(name)
                cases[name] = {"status": "PASS", "notes": "synthetic unit-test evidence", "evidence": [name]}
            for suffix in ("1", "2"):
                (root/('soak'+suffix)).write_text('soak'+suffix)
                cases['soak']['evidence'].append('soak'+suffix)
            end = datetime.now(timezone.utc)
            start = end-timedelta(hours=2)
            # Windows runners may supply a short-name alias for the temp directory.
            (root / "alias").mkdir()
            aliased_root = root / "alias" / ".."
            report = DAILY["review"]({}, "a"*64, "producer", "reviewer", cases, aliased_root,
                                     start.isoformat(), end.isoformat())
            self.assertEqual(report["verdict"], "DAILY USE PASSED")
            for producer, began in (("reviewer", start), (" REVIEWER ", start), ("producer", end-timedelta(minutes=1))):
                self.assertEqual(DAILY["review"]({}, "a"*64, producer, "reviewer", cases, root,
                                               began.isoformat(), end.isoformat())["verdict"], "BLOCKED")


if __name__ == "__main__":
    unittest.main()
