"""Regression checks for the evidence catalog and documentation gate."""

import json
from pathlib import Path
import runpy
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
INDEX = runpy.run_path(str(ROOT / "scripts/proof-index.py"))
CAPTURE = "pi5-fixture-2026-12-12.txt"


class EvidenceIndexTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        (self.root / "proofs").mkdir()
        (self.root / "docs").mkdir()
        self.capture = self.root / "proofs" / CAPTURE
        self.capture.write_bytes(
            b"Board=rpi5-header entered EL2 running EL1\r\n\x1b[32mPASS: boot.\x1b[0m\n"
            b"> PASS: not output\nFAIL: intentional historical failure\n"
            b"child exit=1\nFATAL exception vector=4\nCPU halted.\n"
        )
        sample = INDEX["observe"](self.capture)
        self.registry = self.root / "proofs/captures.json"
        self.registry.write_text(json.dumps({CAPTURE: {
            "date": "2026-12-12", "board": "rpi5-header", "commit": None, "scope": "Test boot",
            "pass": 1, "fail": 2, "anomalies": ["Historical negative test."], "sha256": sample["sha256"],
        }}), encoding="utf-8")
        self.status = self.root / "docs/feature-status.yml"
        self.status.write_text(json.dumps([
            {"feature": level, "maturity": level, "scope": "Fixture",
             "proofs": [{"label": "Fixture", "path": f"proofs/{CAPTURE}"}]}
            for level in INDEX["LEVELS"]
        ]), encoding="utf-8")
        self.readme = self.root / "README.md"
        self.matrix = self.root / "proofs/README.md"
        self.readme.write_text("Intro\n<!-- feature-status:begin -->\n<!-- feature-status:end -->\n", encoding="utf-8")
        self.matrix.write_text("Intro\n<!-- verify-proof:begin -->\n<!-- verify-proof:end -->\n", encoding="utf-8")
        self.verify = INDEX["verify"]

    def test_historical_failures_are_preserved(self):
        self.assertEqual(self.verify(self.root, update=True), 1)
        self.assertEqual(self.verify(self.root), 1)
        matrix = self.matrix.read_text(encoding="utf-8")
        self.assertIn("| Test boot | 1 | 2 | Historical negative test.", matrix)
        self.assertIn("`child exit=1` x1", matrix)
        self.assertIn("Unrecorded", matrix)

    def test_root_alias_is_canonicalized_before_evidence_containment(self):
        alias = self.root / "proofs" / ".."
        self.assertEqual(self.verify(alias, update=True), 1)
        self.assertEqual(self.verify(alias), 1)

    def test_registry_missing_file_or_classification(self):
        extra = self.root / "proofs/unclassified.txt"
        extra.write_text("PASS: extra", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Unclassified captures: unclassified.txt"):
            self.verify(self.root, update=True)
        extra.unlink()
        self.capture.unlink()
        with self.assertRaisesRegex(ValueError, f"Missing capture files: {CAPTURE}"):
            self.verify(self.root)

    def test_capture_change_requires_review(self):
        with self.capture.open("ab") as capture:
            capture.write(b"PASS: unexpected new assertion\n")
        with self.assertRaisesRegex(ValueError, "pass changed"):
            self.verify(self.root)

    def test_both_generated_tables_detect_drift(self):
        self.verify(self.root, update=True)
        for path in (self.readme, self.matrix):
            path.write_text(path.read_text(encoding="utf-8").replace("| Fixture |", "| Drift |")
                            .replace("| Test boot |", "| Drift |"), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Generated documentation drift"):
                self.verify(self.root)
            self.verify(self.root, update=True)
        self.verify(self.root)

    def test_feature_proof_must_exist(self):
        self.status.write_text(self.status.read_text(encoding="utf-8").replace(CAPTURE, "missing.txt"),
                               encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "missing repository evidence"):
            self.verify(self.root, update=True)

    def test_transcript_build_commit_is_indexed(self):
        with self.capture.open("ab") as capture:
            capture.write(b"Build commit=abcdef123456\n")
        record = json.loads(self.registry.read_text(encoding="utf-8"))[CAPTURE]
        record["sha256"] = INDEX["observe"](self.capture)["sha256"]
        self.registry.write_text(json.dumps({CAPTURE: record}), encoding="utf-8")
        self.verify(self.root, update=True)
        self.assertIn("`abcdef123456`", self.matrix.read_text(encoding="utf-8"))
        record["commit"] = "deadbeef"
        self.registry.write_text(json.dumps({CAPTURE: record}), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "commit metadata disagrees"):
            self.verify(self.root)

    def test_hardware_column_reports_capture_freshness(self):
        levels = list(INDEX["LEVELS"])
        (self.root / "docs/proof-coverage.json").write_text(json.dumps({"schema": 1, "features": {
            levels[0]: {"status": "stale", "capture_date": "2026-12-12", "capture_commit": "abcdef1234567",
                        "changed_files": 3},
            levels[1]: {"status": "current", "capture_date": "2026-12-12", "capture_commit": "1234567abcdef",
                        "changed_files": 0},
            levels[2]: {"status": "dirty-capture", "capture_date": "2026-12-13",
                        "capture_commit": "fedcba9876543-dirty", "changed_files": 1},
            levels[3]: {"status": "no-physical-capture"},
        }}), encoding="utf-8")
        self.verify(self.root, update=True)
        readme = self.readme.read_text(encoding="utf-8")
        self.assertIn("| Hardware check |", readme)
        self.assertIn("`abcdef1` 2026-12-12; **3 covered files changed since**", readme)
        self.assertIn("`1234567` 2026-12-12; no covered file changed since", readme)
        self.assertIn("`fedcba9-dirty` 2026-12-13 (uncommitted build); **1 covered file changed since**", readme)
        self.assertIn("None (QEMU or host only)", readme)
        self.verify(self.root)

    def test_hardware_column_without_coverage_file(self):
        self.verify(self.root, update=True)
        self.assertIn("| Not tracked |", self.readme.read_text(encoding="utf-8"))

    def test_maturity_gate_requires_only_referenced_levels(self):
        entries = json.loads(self.status.read_text(encoding="utf-8"))
        self.status.write_text(json.dumps(entries[:-1]), encoding="utf-8")
        self.verify(self.root, update=True)
        self.verify(self.root)
