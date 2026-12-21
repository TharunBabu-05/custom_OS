import pathlib
import hashlib
import json
import runpy
from unittest.mock import patch
from zipfile import ZipFile
import subprocess
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "scripts" / "backup-crypto.mjs"


class BackupCryptoTest(unittest.TestCase):
    def test_failed_restore_leaves_no_destination(self):
        tool = runpy.run_path(str(SCRIPT.with_name("backup-v7.py")))
        restore = tool["restore"]
        with tempfile.TemporaryDirectory() as raw:
            root = pathlib.Path(raw)
            source, destination = root / "archive.zip", root / "disk.img"
            payload = b"data".ljust(512, b"\0")
            for digest, fail_fsck in (("0"*64, False), (hashlib.sha256(payload).hexdigest(), True)):
                with ZipFile(source, "w") as archive:
                    archive.writestr("disk.img", payload)
                    archive.writestr("manifest.json", json.dumps({"format": 1, "bytes": len(payload), "sha256": digest}))
                def verify(*_):
                    if fail_fsck:
                        raise ValueError("invalid filesystem")
                with patch.dict(tool["_restore"].__globals__, {"verify_image": verify}):
                    with self.assertRaises(ValueError):
                        restore(source, destination, None)
                self.assertFalse(destination.exists())

    def test_authenticated_publication(self):
        with tempfile.TemporaryDirectory() as raw:
            root = pathlib.Path(raw)
            key, wrong, source, sealed, restored = (root / name for name in
                                                     ("key", "wrong", "source", "sealed", "restored"))

            def run(*args, success=True):
                result = subprocess.run(["node", str(SCRIPT), *map(str, args)], capture_output=True)
                self.assertEqual(result.returncode == 0, success, result.stderr.decode())

            run("keygen", key)
            run("keygen", wrong)
            source.write_bytes(bytes(range(256)) * 8193)
            run("seal", key, source, sealed)
            run("open", wrong, sealed, restored, success=False)
            self.assertFalse(restored.exists())
            original = sealed.read_bytes()
            for damaged in (original[:-1], original[:40] + bytes([original[40] ^ 1]) + original[41:],
                            original[:8] + bytes([original[8] ^ 1]) + original[9:]):
                sealed.write_bytes(damaged)
                run("open", key, sealed, restored, success=False)
                self.assertFalse(restored.exists())
            sealed.write_bytes(original)
            run("open", key, sealed, restored)
            self.assertEqual(source.read_bytes(), restored.read_bytes())
            run("open", key, sealed, restored, success=False)
            self.assertEqual(source.read_bytes(), restored.read_bytes())


if __name__ == "__main__":
    unittest.main()
