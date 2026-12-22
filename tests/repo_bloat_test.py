from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]
BLOAT = runpy.run_path(str(ROOT / "scripts/check-repo-bloat.py"))


class RepoBloatTest(unittest.TestCase):
    def test_rejects_new_zip_and_any_img_while_allowing_legacy_history(self):
        allowlist = BLOAT["load_allowlist"]()
        self.assertGreater(len(allowlist), 0)
        self.assertEqual(BLOAT["check_tracked_archives"](sorted(allowlist), allowlist), len(allowlist))
        with self.assertRaisesRegex(ValueError, "Tracked disk image"):
            BLOAT["check_tracked_archives"](["image_files/new.img"], allowlist)
        with self.assertRaisesRegex(ValueError, "Newly tracked ZIP archive"):
            BLOAT["check_tracked_archives"](["image_files/brand-new-release.zip"], allowlist)

    def test_rejects_unignored_or_added_status_and_checks_repo_clean(self):
        with self.assertRaisesRegex(ValueError, "Unignored or newly added binary"):
            BLOAT["check_status_lines"](["?? image_files/local-unignored.zip"])
        with self.assertRaisesRegex(ValueError, "Unignored or newly added binary"):
            BLOAT["check_status_lines"](["A  build/disk.img"])
        BLOAT["check_status_lines"]([" M README.md", "?? docs/notes.txt"])
        BLOAT["check_gitignore_rules"](ROOT)
        self.assertGreater(BLOAT["run_check"](), 0)


if __name__ == "__main__":
    unittest.main()
