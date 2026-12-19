import pathlib
import subprocess
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "scripts" / "backup-crypto.mjs"


class BackupCryptoTest(unittest.TestCase):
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
