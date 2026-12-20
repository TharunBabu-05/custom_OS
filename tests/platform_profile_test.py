import copy
import json
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROFILE = runpy.run_path(str(ROOT / "scripts/platform-profile.py"))


class PlatformProfileTest(unittest.TestCase):
    def setUp(self):
        self.path = ROOT / "boards/profiles/rv64-qemu-virt.json"
        self.profile = json.loads(self.path.read_text(encoding="utf-8"))

    def test_reference_profiles_and_invalid_requirements(self):
        references = sorted((ROOT / "boards/profiles").glob("*.json"))
        self.assertEqual(len(references), 4)
        for path in references:
            PROFILE["validate"](json.loads(path.read_text(encoding="utf-8")))
        for field, value in (("schema", 2), ("minimum_ram_mib", True), ("required_checks", ["console"]),
                             ("devices", self.profile["devices"] * 2), ("evidence", ["../outside"])):
            with self.subTest(field=field), self.assertRaises(ValueError):
                PROFILE["validate"](dict(self.profile, **{field: value}))

    def test_evidence_revision_inputs_and_capture(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            uart = base / "test.log"
            checks = self.profile["required_checks"]
            uart.write_text("Build commit=aaaaaaaaaaaa\n" + "\n".join(
                f"PLATFORM_CHECK_V1 {check}={'REQUESTED' if check == 'shutdown' else 'PASS'}"
                for check in checks) + "\n", encoding="utf-8")
            row = {"schema": 1, "revision": "a"*40, "inputs_sha256": "b"*64,
                   "profile": self.profile["id"], "profile_sha256": PROFILE["digest"](self.path),
                   "working_tree_modified": False, "firmware": "sbi", "boot_medium": "virtio-mmio",
                   "ram_mib": 128, "devices": self.profile["devices"], "checks": dict.fromkeys(checks, "PASS"),
                   "kernel_sha256": "c"*64, "image_sha256": "d"*64,
                   "uart": {"path": uart.name, "sha256": PROFILE["digest"](uart)}}
            validate = PROFILE["validate_evidence"]
            validate(self.path, row, base, "a"*40, "b"*64)
            for revision, inputs in (("0"*40, "b"*64), ("a"*40, "0"*64)):
                with self.assertRaises(ValueError):
                    validate(self.path, row, base, revision, inputs)
            incomplete = copy.deepcopy(row)
            incomplete["checks"]["ipi"] = "SKIP"
            with self.assertRaises(ValueError):
                validate(self.path, incomplete, base, "a"*40, "b"*64)
            uart.write_text("Build commit=ffffffffffff\n", encoding="utf-8")
            row["uart"]["sha256"] = PROFILE["digest"](uart)
            with self.assertRaisesRegex(ValueError, "UART build revision differs"):
                validate(self.path, row, base, "a"*40, "b"*64)


if __name__ == "__main__":
    unittest.main()
