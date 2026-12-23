import json
from zipfile import ZipFile
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]
TARGETS = ("aarch64", "riscv64", "x86_64", "pi5")


class QualificationTest(unittest.TestCase):
    def test_sdk_archive_paths(self):
        tool = runpy.run_path(str(ROOT / "scripts/verify-release-set.py"))
        with tempfile.TemporaryDirectory() as temporary:
            archive = Path(temporary) / "sdk.zip"
            for names in (("include/FILE.H", "include/file.h"), ("CON.txt",), ("a/../file",),
                          ("file:stream",), ("folder.",), ("a", "a/b")):
                with ZipFile(archive, "w") as zipped:
                    zipped.writestr("sdk.json", "{}")
                    for name in names:
                        zipped.writestr(name, "fixture")
                with self.assertRaisesRegex(ValueError, "invalid ZIP members"):
                    tool["sdk_inventory"](archive)

    def test_missing_sdk_reports_upstream_failures(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            jobs = root / "jobs.json"
            jobs.write_text(json.dumps({"windows-qemu": {"result": "failure"},
                                        "release-target": {"result": "failure"}}), encoding="utf-8")
            report = root / "qualification.json"
            result = subprocess.run([sys.executable, str(ROOT / "scripts/release-qualification.py"),
                                     str(root), str(report), "--revision", "1" * 40, "--jobs", str(jobs)],
                                    capture_output=True, check=False)
            self.assertEqual(result.returncode, 1)
            payload = json.loads(report.read_text(encoding="utf-8"))
            self.assertEqual(payload["verdict"], "UNQUALIFIED")
            for key in ("created_at", "jobs", "targets", "physical_pi5"):
                self.assertIn(key, payload)
            self.assertEqual(payload["jobs"]["windows-qemu"], "failure")
            errors = payload["errors"]
            self.assertIn("Expected one SDK artifact, found 0", errors)
            self.assertIn("windows-qemu: failure", errors)
            self.assertIn("release-target: failure", errors)

    def test_consolidated_artifact_verdict(self):
        tool = runpy.run_path(str(ROOT / "scripts/release-qualification.py"))
        revision = "1" * 40
        source = {"revision": revision, "inputs_sha256": "2" * 64, "working_tree_modified": False}
        jobs = {job: {"result": "success"} for job in tool["REQUIRED_JOBS"]}
        evidence = {"source": source, "sdk_sha256": "3" * 64, "targets": {}, "manifests": {}}
        metric = {"samples_us": [15, 16, 17], "median_us": 16}
        with tempfile.TemporaryDirectory() as temporary, patch.dict(
                tool["RELEASE"], {"verify_set": lambda *_: evidence}):
            root = Path(temporary)

            def save(path, value):
                path.write_text(json.dumps(value), encoding="utf-8")

            for target in TARGETS:
                folder = root / target
                folder.mkdir()
                archive = {"sha256": "4" * 64, "name": f"{target}.zip"}
                sidecar = folder / "image.manifest.json"
                save(sidecar, {"source": source, "archive": archive,
                               "provenance": {"profile": {}, "toolchain": {}}, "filesystem": {},
                               "payloads": {"disk.img": {}}, "disk": "disk.img"})
                checks = tool["required_checks"](target)
                evidence["targets"][target] = archive
                evidence["manifests"][target] = tool["TOOLS"]["sha"](sidecar)
                save(folder / "result.json", {"target": target, "source": source, "archive": archive,
                                              "manifest_sha256": tool["TOOLS"]["sha"](sidecar),
                                              "outcome": "PASS", "checks": checks})
                save(folder / "reproducibility.json", {target: {
                    "outcome": "PASS", "mismatches": [], "release_archive": archive,
                    "first": {"source": source}, "second": {"source": source},
                }})
                if target != "pi5":
                    save(folder / "io-baseline.json", {"target": target, "revision": revision,
                        "inputs_sha256": source["inputs_sha256"], "archive_sha256": archive["sha256"],
                        "environment": dict.fromkeys(("qemu", "qemu_sha256", "host_cpu", "host_platform",
                            "available_host_cpus", "guest_machine", "guest_cpu", "guest_cpus",
                            "guest_memory", "accelerator", "workload_revision"), 1),
                        "metrics": {"v7-read": metric, "scheduler-child-roundtrip": metric}})
                if target == "aarch64":
                    save(folder / "qualification.json", {**dict.fromkeys(tool["APP_CHECKS"], "success"),
                                                         "archive_sha256": archive["sha256"]})

            def qualify(received_jobs=jobs):
                return tool["qualify"](root, root / "sdk.zip", revision, received_jobs)

            self.assertEqual(qualify()["verdict"], "QUALIFIED (QEMU and host)")
            self.assertIn("windows-qemu: missing", qualify({k: v for k, v in jobs.items() if k != "windows-qemu"})["errors"])
            reproduction = root / "pi5/reproducibility.json"
            saved_reproduction = reproduction.read_text(encoding="utf-8")
            reproduction.unlink()
            self.assertIn("pi5: expected exactly one reproducibility.json, found 0", qualify()["errors"])
            reproduction.write_text(saved_reproduction, encoding="utf-8")
            result = root / "riscv64/result.json"
            saved = result.read_text(encoding="utf-8")
            result.unlink()
            self.assertIn("riscv64: expected exactly one result.json, found 0", qualify()["errors"])
            result.write_text(saved, encoding="utf-8")
            duplicate = root / "duplicate/riscv64/result.json"
            duplicate.parent.mkdir(parents=True)
            duplicate.write_text(saved, encoding="utf-8")
            self.assertIn("riscv64: expected exactly one result.json, found 2", qualify()["errors"])
            duplicate.unlink()
            wrong = json.loads(saved)
            wrong["checks"]["Fork"] = "FAIL"
            save(result, wrong)
            self.assertIn("riscv64: required correctness checks did not pass", qualify()["errors"])
            save(result, json.loads(saved))
            benchmark = root / "riscv64/io-baseline.json"
            profile = json.loads(benchmark.read_text(encoding="utf-8"))
            profile["metrics"]["v7-read"]["median_us"] = 999
            save(benchmark, profile)
            self.assertIn("riscv64: missing valid latency samples for v7-read", qualify()["errors"])
            profile["metrics"]["v7-read"]["median_us"] = 16
            save(benchmark, profile)
            evidence["manifests"]["riscv64"] = "9"*64
            self.assertIn("riscv64: evidence manifest differs from the verified release", qualify()["errors"])
            evidence["manifests"]["riscv64"] = tool["TOOLS"]["sha"](root / "riscv64/image.manifest.json")
            wrong = json.loads(saved)
            wrong["source"]["revision"] = "0" * 40
            save(result, wrong)
            report = qualify()
            self.assertEqual(report["verdict"], "UNQUALIFIED")
            self.assertIn("riscv64: correctness evidence belongs to a different artifact", report["errors"])

    def test_image_success_does_not_hide_application_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for target in TARGETS:
                directory = root / target
                directory.mkdir()
                (directory / "result.json").write_text(
                    json.dumps({"outcome": "PASS", "checks": {"Build": "PASS"}}), encoding="utf-8")
            record = root / "aarch64/qualification.json"
            report = root / "matrix.md"
            command = [sys.executable, str(ROOT / "scripts/test-release-package.py"), "matrix",
                       str(root), str(report), "--require-qualification"]
            checks = dict.fromkeys(("SDK build", "Signed application delivery",
                                    "zlib build", "Signed zlib service", "Three-target SDK contract",
                                    "Portable application profile"), "success")
            missing = subprocess.run(command, cwd=ROOT, capture_output=True, check=False)
            self.assertEqual(missing.returncode, 1, missing.stderr)
            self.assertIn("| SDK build | missing |", report.read_text(encoding="utf-8"))
            record.write_text(json.dumps({**checks, "zlib build": "failure",
                                          "Signed zlib service": "skipped"}), encoding="utf-8")
            failed = subprocess.run(command, cwd=ROOT, capture_output=True, check=False)
            self.assertEqual(failed.returncode, 1, failed.stderr)
            text = report.read_text(encoding="utf-8")
            self.assertIn("| Image acceptance | PASS | PASS | PASS | PASS |", text)
            self.assertIn("| zlib build | failure |", text)
            self.assertIn("| Signed zlib service | skipped |", text)
            self.assertIn("| Release qualification | Unqualified | PASS | PASS | PASS |", text)
            record.write_text(json.dumps(checks), encoding="utf-8")
            subprocess.run(command, cwd=ROOT, capture_output=True, check=True)
            self.assertIn("| Release qualification | PASS | PASS | PASS | PASS |",
                          report.read_text(encoding="utf-8"))
