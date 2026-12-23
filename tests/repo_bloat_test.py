from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BLOAT = runpy.run_path(str(ROOT / "scripts/check-repo-bloat.py"))


class RepoBloatTest(unittest.TestCase):
    def test_rejects_new_zip_and_any_img_while_allowing_legacy_history(self):
        allowlist = BLOAT["load_allowlist"]()
        self.assertGreaterEqual(len(allowlist), 0)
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
        BLOAT["check_status_nul"](b" M README.md\0R  docs/new name.md\0docs/old.zip\0")
        with self.assertRaisesRegex(ValueError, "Unignored or newly added binary"):
            BLOAT["check_status_nul"](b"?? untracked dir/my archive.zip\0")
        with self.assertRaisesRegex(ValueError, "Unignored or newly added binary"):
            BLOAT["check_status_nul"](b"A  images/new disk.img\0")
        BLOAT["check_gitignore_rules"](ROOT)
        self.assertEqual(BLOAT["run_check"](),len(BLOAT["load_allowlist"]()))

    def test_zero_tracked_archives_requires_verified_retirement(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw)
            record={"path":"image_files/old.zip","bytes":123,"sha256":"a"*64,
                    "url":BLOAT["LEGACY_RELEASE"]+"/old.zip","state":"retired"}
            manifest={"schema":1,"archives":[record]}
            with self.assertRaisesRegex(ValueError,"Missing verified remote checksum"):
                BLOAT["check_retirement"](root,set(),manifest)
            record["verified_sha256"]="a"*64
            BLOAT["check_retirement"](root,set(),manifest)
            self.assertEqual(BLOAT["check_tracked_archives"]([],set()),0)
            with self.assertRaisesRegex(ValueError,"must shrink"):
                BLOAT["check_tracked_archives"]([], {record["path"]})


if __name__ == "__main__":
    unittest.main()
