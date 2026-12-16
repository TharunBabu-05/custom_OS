import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
TARGETS = ("aarch64", "riscv64", "x86_64", "pi5")


class QualificationTest(unittest.TestCase):
    def test_image_success_does_not_hide_application_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for target in TARGETS:
                directory = root / target
                directory.mkdir()
                (directory / "result.json").write_text(
                    json.dumps({"outcome": "PASS", "checks": {"Build": "PASS"}}), encoding="utf-8")
            record = root / "aarch64/qualification.json"
            report = root / "matrix.md"
            command = [sys.executable, str(ROOT / "scripts/test-release-package.py"), "matrix",
                       str(root), str(report), "--require-qualification"]
            checks = dict.fromkeys(("SDK build", "Signed application delivery",
                                    "zlib build", "Signed zlib service", "Three-target SDK contract"), "success")
            missing = subprocess.run(command, cwd=ROOT, capture_output=True, check=False)
            self.assertEqual(missing.returncode, 1, missing.stderr)
            self.assertIn("| SDK build | missing |", report.read_text(encoding="utf-8"))
            record.write_text(json.dumps({**checks, "zlib build": "failure",
                                          "Signed zlib service": "skipped"}), encoding="utf-8")
            failed = subprocess.run(command, cwd=ROOT, capture_output=True, check=False)
            self.assertEqual(failed.returncode, 1, failed.stderr)
            text = report.read_text(encoding="utf-8")
            self.assertIn("| Image acceptance | PASS | PASS | PASS | PASS |", text)
            self.assertIn("| zlib build | failure |", text)
            self.assertIn("| Signed zlib service | skipped |", text)
            self.assertIn("| Release qualification | Unqualified | PASS | PASS | PASS |", text)
            record.write_text(json.dumps(checks), encoding="utf-8")
            subprocess.run(command, cwd=ROOT, capture_output=True, check=True)
            self.assertIn("| Release qualification | PASS | PASS | PASS | PASS |",
                          report.read_text(encoding="utf-8"))
