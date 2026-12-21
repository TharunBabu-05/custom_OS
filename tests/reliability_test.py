import json
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DIAGNOSTICS = runpy.run_path(str(ROOT / "scripts/release_diagnostics.py"))
METRICS = runpy.run_path(str(ROOT / "scripts/release-metrics.py"))


class ReliabilityTest(unittest.TestCase):
    def test_truncated_command_log_preserves_original_failure(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root / "commands.jsonl").write_text(
                '{"event":"exit","argv":["compiler"],"status":1}\n{"event":', encoding="utf-8")
            DIAGNOSTICS["failure"](root, "aarch64", "build", RuntimeError("original failure"))
            report = json.loads((root / "failure.json").read_text(encoding="utf-8"))
            self.assertEqual(report["error"], "original failure")
            self.assertEqual(report["invalid_command_lines"], [2])
            self.assertEqual(report["last_process"]["argv"], ["compiler"])

    def test_worst_sample_regression_with_stable_median(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            for name, values in (("baseline", [10, 10, 11]), ("candidate", [10, 10, 30])):
                directory = root / name / "aarch64"
                directory.mkdir(parents=True)
                row = {"target": "aarch64", "environment": {"host": "fixture"}, "qemu": "fixture", "cpus": 1,
                       "metrics": {"read": {"samples_us": values, "median_us": 10}}, "tls_handshake": {}}
                (directory / "io-baseline.json").write_text(json.dumps(row), encoding="utf-8")
            report = METRICS["compare"](root/"candidate", root/"baseline", 0, 20)
            self.assertEqual(report[0]["status"], "regression")
            self.assertEqual(report[0]["change_percent"], 0)
            with self.assertRaises(ValueError):
                METRICS["samples"]({"samples_us": [1, 2, 3], "median_us": 5}, "median_us")


if __name__ == "__main__":
    unittest.main()
