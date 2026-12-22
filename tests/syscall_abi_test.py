from pathlib import Path
import re
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ABI_TOOL = runpy.run_path(str(ROOT / "scripts/syscall-abi.py"))


class SyscallAbiTest(unittest.TestCase):
    def test_v1_1_has_unique_errors_and_preserves_v1_compat(self):
        v1 = ABI_TOOL["load_table"](ROOT / "docs/syscall-abi-v1.tsv", expected_version="1", unique_errors=False)
        v1_1 = ABI_TOOL["load_table"](ROOT / "docs/syscall-abi-v1.1.tsv", expected_version="1.1", unique_errors=True)
        ABI_TOOL["check_v1_compatibility"](v1, v1_1)
        errors = dict(v1_1["error"])
        self.assertEqual(errors["UOS_EDEADLK"], -28)
        self.assertEqual(errors["UOS_EOWNERDEAD"], -29)
        self.assertEqual(errors["UOS_ESTOPPED"], -30)
        self.assertEqual(len(set(errors.values())), len(errors))

    def test_rejects_duplicate_error_or_v1_drift(self):
        original = (ROOT / "docs/syscall-abi-v1.1.tsv").read_text(encoding="utf-8")
        v1 = ABI_TOOL["load_table"](ROOT / "docs/syscall-abi-v1.tsv", expected_version="1", unique_errors=False)
        with tempfile.TemporaryDirectory() as raw:
            dup_path = Path(raw) / "dup.tsv"
            dup_path.write_text(original.replace("UOS_ESTOPPED\t-30", "UOS_ESTOPPED\t-28"), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Duplicate ABI error value -28"):
                ABI_TOOL["load_table"](dup_path, expected_version="1.1", unique_errors=True)
            bad_deadlk = Path(raw) / "bad.tsv"
            bad_deadlk.write_text(original.replace("UOS_EDEADLK\t-28", "UOS_EDEADLK\t-31"), encoding="utf-8")
            broken = ABI_TOOL["load_table"](bad_deadlk, expected_version="1.1", unique_errors=True)
            with self.assertRaisesRegex(ValueError, "UOS_EDEADLK"):
                ABI_TOOL["check_v1_compatibility"](v1, broken)

    def test_headers_and_capabilities_match_v1_1(self):
        header = (ROOT / "include/user_abi.h").read_text(encoding="utf-8")
        self.assertIn("#define UOS_EDEADLK (-28LL)", header)
        self.assertIn("#define UOS_ESTOPPED (-30LL)", header)
        versions = (ROOT / "include/sdk_version.h").read_text(encoding="utf-8")
        self.assertRegex(versions, r"#define OUROS_SYSCALL_ABI_VERSION 1\b")
        self.assertRegex(versions, r"#define OUROS_SYSCALL_ABI_MINOR 1\b")
        caps = (ROOT / "include/sdk_caps.h").read_text(encoding="utf-8")
        self.assertIn("abi_v1_1", caps)
        sdk_json = (ROOT / "user/sdk/capabilities.json").read_text(encoding="utf-8")
        self.assertIn('"syscall_abi_minor": 1', sdk_json)
        self.assertIn('"abi_v1_1"', sdk_json)


if __name__ == "__main__":
    unittest.main()
