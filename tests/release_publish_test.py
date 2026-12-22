import json
import hashlib
from pathlib import Path
import runpy
import tempfile
import unittest
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
PUBLISH = runpy.run_path(str(ROOT / "scripts/publish-release.py"))
MANIFEST = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))


def make_fixture(directory, sdk_path, source):
    directory.mkdir(parents=True, exist_ok=True)
    with ZipFile(sdk_path, "w") as sdk_zip:
        payloads = {f"targets/{arch}/user.ld": arch.encode() for arch in ("aarch64", "riscv64", "x86_64")}
        sdk_manifest = {"schema": 1, "sdk_version": 1, "syscall_abi": 1,
                        "source": source, "source_revision": source["revision"], "targets": ["aarch64", "riscv64", "x86_64"],
                        "sha256": {name: hashlib.sha256(data).hexdigest() for name, data in payloads.items()}}
        sdk_zip.writestr("sdk.json", json.dumps(sdk_manifest))
        for name, data in payloads.items():
            sdk_zip.writestr(name, data)
    sdk_sha = PUBLISH["file_sha256"](sdk_path)
    targets = MANIFEST["TARGETS"]
    archives = {
        "aarch64": "OurOS-QEMU-AArch64-release.zip",
        "riscv64": "OurOS-QEMU-RV64-release.zip",
        "x86_64": "OurOS-QEMU-x86_64-release.zip",
        "pi5": "OurOS-Pi5-header-AB-release.zip",
    }
    for target, name in archives.items():
        zip_path = directory / target / name
        zip_path.parent.mkdir(parents=True, exist_ok=True)
        with ZipFile(zip_path, "w") as archive:
            archive.writestr("payload.txt", target)
        arch = "aarch64" if target == "pi5" else target
        manifest = {
            "target": target,
            "source": source,
            "archive": {"name": name, "sha256": PUBLISH["file_sha256"](zip_path)},
            "payloads": [],
            "disk": f"{target}.img",
            "boot_kernels": [],
            "filesystem": {"format": "OurFS v7"},
            "provenance": {"sdk": {"architecture": arch,
                                   "projection_sha256": "e"*64,
                                   "version": 1, "syscall_abi": 1}},
        }
        # Bypass verify_set only when mocked? Better: populate exact verify_set fixture?
        # Here just patch verify_set in test so we verify staging + SHA256SUMS + gh dry-run!
        zip_path.with_suffix(".manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    return sdk_sha


class ReleasePublishTest(unittest.TestCase):
    def test_stage_and_dry_run_publish_github_release(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            rel_dir = root / "release-download"
            sum_dir = root / "release-summary"
            out_dir = root / "github-release"
            sdk = rel_dir / "aarch64" / "sdk" / "OurOS-SDK-v1.zip"
            sdk.parent.mkdir(parents=True, exist_ok=True)
            source = {"revision": "a"*40, "inputs_sha256": "b"*64, "working_tree_modified": False}
            make_fixture(rel_dir, sdk, source)
            sum_dir.mkdir(parents=True, exist_ok=True)
            (sum_dir / "qualification.json").write_text('{"verdict":"PASS"}\n', encoding="utf-8")
            (sum_dir / "matrix.md").write_text("| aarch64 | PASS |\n", encoding="utf-8")

            # Use a lightweight verify_set stub so we test staging, SHA256SUMS, and gh CLI command construction cleanly.
            saved_verify = PUBLISH["VERIFY_SET"]["verify_set"]
            try:
                PUBLISH["VERIFY_SET"]["verify_set"] = lambda d, s: {
                    "source": source,
                    "sdk_sha256": PUBLISH["file_sha256"](s),
                    "targets": {t: {"name": archive.name, "sha256": PUBLISH["file_sha256"](archive)}
                                for t, (_, archive) in PUBLISH["discover_archives"](d).items()},
                    "manifests": {t: PUBLISH["file_sha256"](sidecar)
                                  for t, (sidecar, _) in PUBLISH["discover_archives"](d).items()},
                }
                meta = PUBLISH["stage_release"](rel_dir, sum_dir, out_dir, tag="v1.1.0")
                self.assertEqual(meta["tag"], "v1.1.0")
                sums = (out_dir / "assets" / "SHA256SUMS.txt").read_text(encoding="utf-8")
                self.assertIn("OurOS-SDK-v1.zip", sums)
                self.assertIn("qualification.json", sums)
                self.assertIn("OurOS-Pi5-header-AB-release.zip", sums)
                self.assertIn("release-sbom.json", sums)
                bom = json.loads((out_dir / "assets" / "release-sbom.json").read_text(encoding="utf-8"))
                self.assertEqual(bom["abi"], {"major": 1, "minor": 1})
                self.assertEqual(bom["source"], source)
                dry = PUBLISH["publish_release"](out_dir, "v1.1.0", repo="owner/repo", dry_run=True)
                self.assertEqual(dry["mode"], "dry-run")
                self.assertEqual(dry["asset_count"], len(meta["assets"]) + 1)
                self.assertTrue(any(arg.endswith("SHA256SUMS.txt") for arg in dry["create_cmd"]))
                self.assertIn("--verify-tag", dry["create_cmd"])
                self.assertNotIn("--clobber", dry["upload_cmd"])
                second = root / "clean-room"
                PUBLISH["stage_release"](rel_dir, sum_dir, second, tag="v1.1.0")
                self.assertEqual({p.name: PUBLISH["file_sha256"](p) for p in (out_dir / "assets").iterdir()},
                                 {p.name: PUBLISH["file_sha256"](p) for p in (second / "assets").iterdir()})
                with self.assertRaisesRegex(ValueError, "differs from the staged release tag"):
                    PUBLISH["publish_release"](out_dir, "v1.2.0", dry_run=True)
                (out_dir / "assets" / "release-sbom.json").write_text("{}", encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "asset changed"):
                    PUBLISH["publish_release"](out_dir, "v1.1.0", dry_run=True)
            finally:
                PUBLISH["VERIFY_SET"]["verify_set"] = saved_verify


if __name__ == "__main__":
    unittest.main()
