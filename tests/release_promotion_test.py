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
        self.ci = {"verdict": "QUALIFIED (QEMU and host)", "errors": [],
                   "source": self.source, "source_revision": self.source["revision"],
                   "sdk_sha256": "7"*64,
                   "jobs": dict.fromkeys(PROMOTE["CI"]["REQUIRED_JOBS"], "success"),
                   "targets": {target: {"archive": copy.deepcopy(self.archive), "image": copy.deepcopy(self.image),
                                        "manifest_sha256": self.manifest,
                                        "correctness": PROMOTE["CI"]["required_checks"](target)}
                               for target in PROMOTE["INSTALL"]}}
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

    def test_missing_reports_fail_closed(self):
        self.replay = {}
        self.assertIn("Replay: required report missing", self.evaluate()["errors"])
        self.physical = {}
        self.assertIn("Physical: required report missing", self.evaluate()["errors"])
        self.ci = {}
        self.assertIn("CI: required report missing", self.evaluate()["errors"])

    def test_wrong_image_or_same_host(self):
        self.physical["candidate"]["image"]["sha256"] = "9"*64
        self.replay["replay_host_id"] = "f"*64
        self.assertEqual(self.evaluate()["errors"], [
            "Physical: candidate or manifest differs", "Replay: a different host identity is required"])

    def test_upgrade_requires_ordered_unique_boot_evidence(self):
        candidate = {**self.candidate, "boot_kernels": {"1": "1"*64}}
        old = {"source": {"revision": "2"*40, "working_tree_modified": False}, "boot_kernels": {"1": "3"*64}}
        phases = (("stage", "1", old), ("commit", "4", candidate), ("stage-failure", "4", candidate),
                  ("watchdog", "1", old), ("recovered", "4", candidate))
        upgrade = {"verdict": "VERSION UPGRADE PASSED", "candidate": candidate, "old": old,
                   "release_manifest": {"sha256": self.manifest}, "boots": [
                       {"phase": phase, "partition": partition, "revision": release["source"]["revision"],
                        "kernel_sha256": release["boot_kernels"]["1"], "capture_sha256": str(i)*64}
                       for i, (phase, partition, release) in enumerate(phases)]}
        self.assertTrue(PROMOTE["valid_upgrade"](upgrade, candidate, self.manifest))
        upgrade["boots"][4]["capture_sha256"] = upgrade["boots"][0]["capture_sha256"]
        self.assertFalse(PROMOTE["valid_upgrade"](upgrade, candidate, self.manifest))
        upgrade["boots"][4]["capture_sha256"] = "4"*64
        upgrade["boots"][1]["kernel_sha256"] = old["boot_kernels"]["1"]
        self.assertFalse(PROMOTE["valid_upgrade"](upgrade, candidate, self.manifest))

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
