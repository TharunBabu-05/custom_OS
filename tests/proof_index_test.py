"""Regression checks for the evidence catalog and documentation gate."""

import json
from pathlib import Path
import runpy
import subprocess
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
        self.readme.write_text("Intro\n<!-- feature-summary:begin -->\n<!-- feature-summary:end -->\n", encoding="utf-8")
        self.table = self.root / "docs/feature-status.md"
        self.table.write_text("Intro\n<!-- feature-status:begin -->\n<!-- feature-status:end -->\n", encoding="utf-8")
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
        for path in (self.table, self.matrix):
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
        readme = self.table.read_text(encoding="utf-8")
        self.assertIn("| Hardware check |", readme)
        self.assertIn("`abcdef1` 2026-12-12; **3 covered files changed since**", readme)
        self.assertIn("`1234567` 2026-12-12; no covered file changed since", readme)
        self.assertIn("`fedcba9-dirty` 2026-12-13 (uncommitted build); **1 covered file changed since**", readme)
        self.assertIn("None (QEMU or host only)", readme)
        self.verify(self.root)

    def test_stale_works_rows_need_recheck(self):
        def maturity(status):
            entry = {"status": status, "capture_date": "2026-12-12", "capture_commit": "abcdef1234567",
                     "changed_files": 0 if status == "current" else 2}
            (self.root / "docs/proof-coverage.json").write_text(
                json.dumps({"schema": 1, "features": {"works": entry, "partial": entry}}), encoding="utf-8")
            self.verify(self.root, update=True)
            rows = [line.split("|") for line in self.table.read_text(encoding="utf-8").splitlines()
                    if line.startswith("| works |") or line.startswith("| partial |")]
            return {row[1].strip(): row[2].strip() for row in rows}

        for status in ("stale", "dirty-capture", "unrecorded-commit", "commit-unavailable"):
            self.assertEqual(maturity(status), {"works": "**works** (needs re-check)", "partial": "**partial**"})
        self.assertEqual(maturity("current"), {"works": "**works**", "partial": "**partial**"})
        self.assertEqual(maturity("no-physical-capture"), {"works": "**works**", "partial": "**partial**"})

    def test_readme_summary_counts_levels_and_links_the_table(self):
        (self.root / "docs/proof-coverage.json").write_text(json.dumps({"schema": 1, "features": {
            "works": {"status": "stale", "capture_date": "2026-12-12", "capture_commit": "abcdef1234567",
                      "changed_files": 2}}}), encoding="utf-8")
        self.verify(self.root, update=True)
        readme = self.readme.read_text(encoding="utf-8")
        self.assertIn("- **works**: 1 feature, 1 of them marked *needs re-check*", readme)
        self.assertIn("- **partial**: 1 feature.", readme)
        self.assertIn("](docs/feature-status.md)", readme)
        self.assertNotIn("| Feature |", readme)
        table = self.table.read_text(encoding="utf-8")
        self.assertIn(f"](../proofs/{CAPTURE})", table)
        self.readme.write_text(readme.replace("1 feature,", "2 features,"), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Generated documentation drift in README.md"):
            self.verify(self.root)

    def test_hardware_column_without_coverage_file(self):
        self.verify(self.root, update=True)
        self.assertIn("| Not tracked |", self.table.read_text(encoding="utf-8"))

    def test_maturity_gate_requires_only_referenced_levels(self):
        entries = json.loads(self.status.read_text(encoding="utf-8"))
        self.status.write_text(json.dumps(entries[:-1]), encoding="utf-8")
        self.verify(self.root, update=True)
        self.verify(self.root)


class LayoutOnlyTest(unittest.TestCase):
    """Formatting-only edits must not mark hardware evidence stale; code edits must."""

    tokens = staticmethod(INDEX["c_tokens"])
    ORIGINAL = (b"#define TWICE(x) ((x)+(x))\nstatic int f(int a){if(a) return 1;//x\n"
                b"  /* two\n     lines */ return a-- -1;}\n")

    def test_formatting_keeps_tokens(self):
        formatted = (b"#define TWICE(x) ((x) + (x))\r\nstatic int f(int a)\r\n{\r\n    if (a) return 1; // x\r\n"
                     b"    /* two\r\n       lines */\r\n    return a-- - 1;\r\n}\r\n")
        self.assertEqual(self.tokens(self.ORIGINAL), self.tokens(formatted))
        spliced = b"#define TWICE(x) \\\n    ((x) + (x))\n" + self.ORIGINAL.split(b"\n", 1)[1]
        self.assertEqual(self.tokens(self.ORIGINAL), self.tokens(spliced))

    def test_code_edits_change_tokens(self):
        for edited in (self.ORIGINAL.replace(b"a-- -1", b"a- --1"),
                       self.ORIGINAL.replace(b"return 1;", b"return 2;"),
                       self.ORIGINAL.replace(b"two", b"three"),
                       self.ORIGINAL.replace(b"((x)+(x))\n", b"((x)+(x)) ")):
            self.assertNotEqual(self.tokens(self.ORIGINAL), self.tokens(edited))

    def test_git_comparison(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name)
        git = lambda *args: subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)
        git("init", "-q")
        for name in ("a.c", "b.c", "notes.txt"):
            (root / name).write_bytes(self.ORIGINAL)
        git("add", ".")
        git("-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-qm", "base")
        commit = git("rev-parse", "HEAD").stdout.decode().strip()
        (root / "a.c").write_bytes(self.ORIGINAL.replace(b"){", b")\n{\n"))
        (root / "b.c").write_bytes(self.ORIGINAL.replace(b"return 1", b"return 3"))
        (root / "notes.txt").write_bytes(self.ORIGINAL.replace(b"){", b")\n{\n"))
        layout_only = INDEX["LayoutOnly"](root)
        try:
            self.assertTrue(layout_only(commit, "a.c"))
            self.assertFalse(layout_only(commit, "b.c"))
            self.assertFalse(layout_only(commit, "notes.txt"))
            self.assertFalse(layout_only(commit, "missing.c"))
        finally:
            layout_only.close()