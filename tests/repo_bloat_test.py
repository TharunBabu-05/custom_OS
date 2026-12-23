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


    def test_retire_only_verified_uploads(self):
        import io, json, subprocess
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            def git(*args):
                subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)
            git("init", "-q"); git("config", "user.email", "t@example.invalid"); git("config", "user.name", "T")
            (root / "image_files").mkdir(); (root / "boards").mkdir(); (root / "docs").mkdir()
            (root / "image_files/a.zip").write_bytes(b"archive-a")
            (root / "image_files/b.zip").write_bytes(b"archive-b")
            (root / "README.md").write_text("[A](image_files/a.zip) [B](image_files/b.zip)\n", encoding="utf-8")
            (root / "docs/guide.md").write_text("[A](../image_files/a.zip)\n", encoding="utf-8")
            (root / "boards/legacy-zip-allowlist.txt").write_text("image_files/a.zip\nimage_files/b.zip\n", encoding="utf-8")
            git("add", "-A"); git("commit", "-q", "-m", "fixture")
            allowlist = BLOAT["load_allowlist"](root / "boards/legacy-zip-allowlist.txt")
            manifest = BLOAT["prepare_retirement"](root, allowlist)
            (root / "boards/archive-retirement.json").write_text(json.dumps(manifest), encoding="utf-8")
            uploads = {BLOAT["LEGACY_RELEASE"] + "/a.zip": b"archive-a"}
            def fetch(url, timeout):
                if url not in uploads:
                    raise OSError("404")
                return io.BytesIO(uploads[url])
            retired, missing = BLOAT["retire_verified"](root, fetch=fetch)
            self.assertEqual((retired, missing), (["image_files/a.zip"], ["image_files/b.zip"]))
            tracked = subprocess.check_output(["git", "ls-files"], cwd=root, text=True).split()
            self.assertNotIn("image_files/a.zip", tracked)
            self.assertTrue((root / "image_files/a.zip").is_file())
            self.assertEqual(BLOAT["load_allowlist"](root / "boards/legacy-zip-allowlist.txt"), {"image_files/b.zip"})
            url = BLOAT["LEGACY_RELEASE"] + "/a.zip"
            self.assertEqual((root / "README.md").read_text(encoding="utf-8"), f"[A]({url}) [B](image_files/b.zip)\n")
            self.assertEqual((root / "docs/guide.md").read_text(encoding="utf-8"), f"[A]({url})\n")
            saved = json.loads((root / "boards/archive-retirement.json").read_text(encoding="utf-8"))
            BLOAT["check_retirement"](root, {"image_files/b.zip"}, saved)
            uploads[BLOAT["LEGACY_RELEASE"] + "/b.zip"] = b"tampered"
            with self.assertRaisesRegex(ValueError, "differs from the tracked archive"):
                BLOAT["retire_verified"](root, fetch=fetch)


if __name__ == "__main__":
    unittest.main()
