"""Regression checks for scripts/check-commit-scope.py."""

from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCOPE = runpy.run_path(str(ROOT / "scripts/check-commit-scope.py"))


class CommitScopeTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.git("init", "-q")
        self.git("config", "user.email", "test@example.invalid")
        self.git("config", "user.name", "Scope Test")
        self.write("README.md", "base\n")
        self.base = self.commit("base")

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.root), *args], text=True).strip()

    def write(self, path, text):
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", message)
        return self.git("rev-parse", "HEAD")

    def test_subsystem_classification(self):
        subsystem = SCOPE["subsystem"]
        self.assertEqual(subsystem("kernel/process/vm.c"), "kernel/process")
        self.assertEqual(subsystem("drivers/storage/usb_bot.c"), "drivers/storage")
        self.assertEqual(subsystem("network/tcp.c"), "network")
        for neutral in ("tests/x.c", "docs/a.md", "include/x.h", "scripts/build.ps1", "README.md"):
            self.assertIsNone(subsystem(neutral))

    def test_focused_commit_passes_with_tests_and_scripts(self):
        for path in ("kernel/process/a.c", "kernel/syscall/b.c", "tests/a_host.c", "scripts/build.ps1", "include/a.h"):
            self.write(path, "int x;\n")
        self.commit("focused change")
        self.assertEqual(SCOPE["check"](self.root, f"{self.base}..HEAD"), [])

    def test_mixed_commit_fails_unless_explained(self):
        for path in ("kernel/process/a.c", "drivers/usb/b.c", "network/c.c", "lib/d.c"):
            self.write(path, "int x;\n")
        self.commit("mixed change")
        problems = SCOPE["check"](self.root, f"{self.base}..HEAD")
        self.assertEqual(len(problems), 1)
        self.assertIn("4 subsystems", problems[0])
        self.write("lib/d.c", "int y;\n")
        self.write("network/c.c", "int y;\n")
        self.write("kernel/process/a.c", "int y;\n")
        self.write("drivers/usb/b.c", "int y;\n")
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "style: mechanical\n\nScope-Exception: reformat verified by identical binaries")
        self.assertEqual(len(SCOPE["check"](self.root, f"{self.base}..HEAD")), 1)
        self.assertEqual(SCOPE["check"](self.root, "HEAD"), [])

    def test_large_commit_fails(self):
        self.write("kernel/core/big.c", "".join(f"int v{i};\n" for i in range(SCOPE["MAX_CODE_LINES"] + 1)))
        self.commit("too large")
        self.assertIn("changed code lines", SCOPE["check"](self.root, "HEAD")[0])

    def test_layout_only_reformat_is_not_counted(self):
        dense = "".join(f"int v{i}=0;int w{i}=1;\n" for i in range(SCOPE["MAX_CODE_LINES"]))
        paths = ("kernel/process/a.c", "drivers/usb/b.c", "network/c.c", "lib/d.h")
        for path in paths:
            self.write(path, dense)
        self.commit("dense code\n\nScope-Exception: fixture")
        for path in paths:
            self.write(path, dense.replace("=", " = ").replace(";int", ";\nint"))
        self.commit("style: reformat")
        self.assertEqual(SCOPE["check"](self.root, "HEAD"), [])
        # One real edit among the reformatted files is counted on its own.
        self.write("network/c.c", dense.replace("v0=0", "v0=7"))
        self.write("lib/d.h", dense.replace("=", " = ").replace(";int", ";\nint").replace("w5 = 1", "w5 = 2"))
        self.commit("change two values")
        problems = SCOPE["check"](self.root, "HEAD")
        self.assertEqual(len(problems), 1)
        self.assertIn("changed code lines", problems[0])
        self.assertNotIn("subsystems", problems[0])

    def test_commit_subjects(self):
        problem = SCOPE["subject_problem"]
        for good in ("fix(net): derive TCP ISNs per RFC 6528", "docs: index the guides", "feat(kernel/process)!: x"):
            self.assertIsNone(problem(good), good)
        self.assertIn("type(scope):", problem("DHCP passed on your Pi. It received an address"))
        self.assertIn("type(scope):", problem("Implemented the next phase"))
        self.assertIn("type(scope):", problem("fix:missing space"))
        self.assertIn("characters", problem("fix(net): " + "x" * 70))
        self.assertIn("period", problem("fix(net): end with a period."))
        self.write("README.md", "next\n")
        self.commit("I implemented the next phase")
        self.assertEqual(len(SCOPE["check_subjects"](self.root, "HEAD")), 1)
        self.write("README.md", "again\n")
        self.commit("docs: describe the next phase")
        self.assertEqual(SCOPE["check_subjects"](self.root, "HEAD"), [])

    def test_unknown_start_checks_only_the_tip(self):
        self.write("kernel/core/a.c", "int x;\n")
        self.commit("tip")
        self.assertEqual(SCOPE["check"](self.root, "0" * 40 + "..HEAD"), [])


if __name__ == "__main__":
    unittest.main()
