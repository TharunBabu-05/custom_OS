from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(ROOT / "scripts/portable-release.py"))


class PortableReleaseTest(unittest.TestCase):
    def candidate(self):
        return {"source": {"working_tree_modified": False, "revision": "a"*40}, "sdk_sha256": "e"*64,
                "targets": {name: {"archive": {"sha256": "b"*64}, "image": {"sha256": "c"*64},
                                   "manifest_sha256": "d"*64} for name in RELEASE["POLICY"]["targets"]}}

    def test_missing_physical_and_same_host_block(self):
        candidate = self.candidate()
        result = RELEASE["gate"](candidate, {}, "a"*64, {"inventory": candidate, "host_id": "a"*64}, [])
        self.assertEqual(result["verdict"], "BLOCKED")
        self.assertIsNone(result["supported_until"])
        self.assertIn("Independent exact-inventory replay required", result["errors"])
        self.assertIn("pc-desktop: physical workload pending", result["errors"])

    def test_workload_requires_recent_distinct_matching_captures(self):
        candidate = self.candidate()
        row = RELEASE["workload_template"](candidate, "pc-desktop", "x86_64")
        now = datetime.now(timezone.utc)
        row.update(operator="test operator", board="fixture", firmware="fixture",
                   started_at=(now-timedelta(hours=3)).isoformat(), finished_at=now.isoformat())
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            path = root / "observations.json"
            for name, check in row["checks"].items():
                capture = root / (name+".txt")
                capture.write_text(name, encoding="utf-8")
                check.update(status="PASS", notes="Synthetic observation", evidence=[{"file": capture.name, "sha256": RELEASE["SHA"](capture)}])
            path.write_text(json.dumps(row), encoding="utf-8")
            self.assertEqual(RELEASE["physical"](candidate, path), "pc-desktop")
            (root / "boot.txt").write_text("changed", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "digest"):
                RELEASE["physical"](candidate, path)


if __name__ == "__main__":
    unittest.main()
