"""Regression checks for scripts/check-hardware-freeze.py."""

import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
FREEZE = runpy.run_path(str(ROOT / "scripts/check-hardware-freeze.py"))


class HardwareFreezeTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.git("init", "-q")
        self.git("config", "user.email", "test@example.invalid")
        self.git("config", "user.name", "Freeze Test")
        self.git("config", "core.autocrlf", "false")
        (self.root / "drivers").mkdir()
        (self.root / "docs").mkdir()
        self.write("drivers/pi_only.c", "int pi;\n")
        self.write("drivers/shared.c", "int shared;\n")
        self.since = self.commit("base")
        self.freeze({"approved": []})

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.root), *args], text=True).strip()

    def write(self, path, text):
        (self.root / path).write_text(text, encoding="utf-8")

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", message)
        return self.git("rev-parse", "HEAD")

    def freeze(self, extra):
        data = {"reason": "No board available.", "since": self.since, "paths": ["drivers/pi_only.c"],
                "approved": []}
        data.update(extra)
        self.write("docs/hardware-freeze.json", json.dumps(data))

    def test_unfrozen_change_passes(self):
        self.write("drivers/shared.c", "int shared = 1;\n")
        self.commit("shared change")
        self.assertEqual(FREEZE["check"](self.root), [])

    def test_frozen_commit_fails_until_approved(self):
        self.write("drivers/pi_only.c", "int pi = 1;\n")
        change = self.commit("touch frozen driver")
        problems = FREEZE["check"](self.root)
        self.assertEqual(len(problems), 1)
        self.assertIn("touch frozen driver: drivers/pi_only.c", problems[0])
        self.freeze({"approved": [{"commit": change[:10], "reason": "Re-run on a Pi 5."}]})
        self.assertEqual(FREEZE["check"](self.root), [])

    def test_uncommitted_change_is_reported(self):
        self.write("drivers/pi_only.c", "int pi = 2;\n")
        self.assertEqual(FREEZE["check"](self.root), ["uncommitted: drivers/pi_only.c"])
        self.assertEqual(FREEZE["check"](self.root, include_worktree=False), [])

    def test_invalid_configuration_is_rejected(self):
        self.freeze({"paths": ["drivers/missing.c"]})
        with self.assertRaisesRegex(ValueError, "matches no tracked file"):
            FREEZE["check"](self.root)
        self.freeze({"approved": [{"commit": "abc", "reason": "short"}]})
        with self.assertRaisesRegex(ValueError, "7\\+ hex digits"):
            FREEZE["check"](self.root)
        self.freeze({"since": "0" * 40})
        with self.assertRaisesRegex(ValueError, "not in this history"):
            FREEZE["check"](self.root)

    def test_missing_file_lifts_the_freeze(self):
        (self.root / "docs/hardware-freeze.json").unlink()
        self.write("drivers/pi_only.c", "int pi = 3;\n")
        self.commit("after freeze lifted")
        self.assertEqual(FREEZE["check"](self.root), [])


if __name__ == "__main__":
    unittest.main()
