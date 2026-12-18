import copy
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROMOTE = runpy.run_path(str(ROOT / "scripts/promote-release.py"))


class PromotionTest(unittest.TestCase):
    def setUp(self):
        self.source = {"revision": "a"*40, "working_tree_modified": False}
        self.archive = {"name": "release.zip", "sha256": "b"*64}
        self.image = {"name": "release.img", "sha256": "c"*64}
        self.manifest = "d"*64
        self.candidate = {"source": self.source, "archive": self.archive, "image": self.image}
        checks = dict.fromkeys(("Build", "ZIP and manifest", "Offline fsck", "Backup restore",
                               "Signed A/B recovery", "Prior release upgrade", "I/O baseline",
                               "OurHV operations", "Staged signed install"), "PASS")
        row = {"archive": self.archive, "image": self.image, "manifest_sha256": self.manifest,
               "correctness": checks}
        self.ci = {"verdict": "QUALIFIED (QEMU and host)", "errors": [],
                   "source": self.source, "source_revision": self.source["revision"],
                   "jobs": dict.fromkeys(PROMOTE["CI"]["REQUIRED_JOBS"], "success"),
                   "targets": {target: copy.deepcopy(row) for target in PROMOTE["INSTALL"]}}
        binding = {"candidate": copy.deepcopy(self.candidate), "release_manifest": {"sha256": self.manifest}}
        self.physical = {**copy.deepcopy(binding), "verdict": "PHYSICAL CHECKS PASSED",
                         "flash_readback": {"sha256": self.image["sha256"]},
                         "checks": {str(key): {"status": "PASS"} for key in range(206, 210)}}
        self.replay = {**copy.deepcopy(binding), "verdict": "ARTIFACT REPLAY PASSED",
                       "restored_sha256": self.image["sha256"], "verified_target": "pi5",
                       "checks": dict.fromkeys(("archive", "factory_image", "backup_restore",
                                                "signed_install_qemu"), "PASS"),
                       "replay_host_id": "e"*64}

    def evaluate(self):
        return PROMOTE["evaluate"](self.candidate, self.manifest, self.ci,
                                   self.physical, self.replay, "f"*64, [])

    def test_matching_reports_and_changed_capability(self):
        self.assertEqual(self.evaluate()["verdict"], "PROMOTABLE")
        self.ci["targets"]["riscv64"]["correctness"]["Offline fsck"] = "FAIL"
        report = self.evaluate()
        self.assertEqual(report["verdict"], "BLOCKED")
        self.assertIn("Offline fsck · FAIL", PROMOTE["markdown"](report))

    def test_wrong_image_or_same_host(self):
        self.physical["candidate"]["image"]["sha256"] = "9"*64
        self.replay["replay_host_id"] = "f"*64
        self.assertEqual(self.evaluate()["errors"], [
            "Physical: candidate or manifest differs", "Replay: a different host identity is required"])

    def test_missing_duplicate_stale_and_future_reports(self):
        now = datetime.now(timezone.utc)
        with tempfile.TemporaryDirectory() as work:
            report = Path(work)/"report.json"
            for paths, delta, expected in (([], 0, "found 0"), ([report, report], 0, "found 2"),
                                           ([report], -31, "stale"), ([report], 1, "future")):
                report.write_text(json.dumps({"created_at": (now+timedelta(days=delta)).isoformat()}))
                errors = []
                self.assertEqual(PROMOTE["evidence"](paths, "CI", now, errors), {})
                self.assertIn(expected, errors[0])


if __name__ == "__main__":
    unittest.main()
