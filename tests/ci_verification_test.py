import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]


class FixtureTest(unittest.TestCase):
    def test_hosted_latency_calibration_is_bounded(self):
        tool = runpy.run_path(str(ROOT / "scripts/io_pressure_budget.py"))
        idle = {"latency_us": {"p50": 24479, "p95": 26256, "p99": 27739}}
        loaded = {"latency_us": {"p50": 25833, "p95": 56004, "p99": 56573},
                  "intervals_us": [], "worker_spans_us": []}
        reference = tool["latency_budget"](idle, False)
        hosted = tool["latency_budget"](idle, True)
        self.assertEqual(tool["over_budget"](loaded, idle, reference), ["p50", "p95"])
        self.assertEqual(tool["over_budget"](loaded, idle, hosted), [])
        self.assertEqual(tool["latency_budget"]({"latency_us": {"p50": 100000}}, True),
                         {"p50": 37500, "p95": 75000, "p99": 112500})
        idle["latency_us"]["p50"] = 32208
        loaded["latency_us"] = {"p50": 33353, "p95": 70212, "p99": 72538}
        self.assertEqual(tool["over_budget"](loaded, idle, tool["latency_budget"](idle, True)), [])
        loaded["latency_us"]["p95"] = 76000
        self.assertEqual(tool["over_budget"](loaded, idle, hosted), ["p95"])

    def test_component_swap_in_resealed_archive(self):
        tool = runpy.run_path(str(ROOT / "scripts/ci-fixture.py"))
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            names = [tool["IMAGE"], "build/rpi5-header/ouros-rpi5.img",
                     *(f"build/{target}/kernel.bin" for target in tool["KERNELS"]),
                     *(f"build/apps/{app}.ELF" for app in ("SHELL", "FSCHK", "TCPSRV"))]
            for name in names:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(name.encode())
            manifest = tool["seal"](root, "tip", "42")
            tool["verify"](root, manifest, "tip", "42")
            with self.assertRaisesRegex(ValueError, "revision or workflow run"):
                tool["verify"](root, manifest, "stale", "42")
            for name in names[2:3] + names[-2:-1]:
                path = root / name
                original = path.read_bytes()
                path.write_bytes(b"old payload")
                with self.assertRaisesRegex(ValueError, name):
                    tool["verify"](root, manifest, "tip", "42")
                path.write_bytes(original)


class EvidenceTest(unittest.TestCase):
    def test_failure_survives_guest_exit_startup_and_timeout(self):
        evidence = runpy.run_path(str(ROOT / "scripts/ci_qemu.py"))["Evidence"]
        with tempfile.TemporaryDirectory() as temporary, patch.dict(os.environ, {
                "OUROS_QEMU_EVIDENCE": temporary, "OUROS_FIXTURE_SHA256": "abc"}):
            for state in ("guest exit", "timeout", "startup failure"):
                command = [sys.executable, "-u", "-c",
                           "import sys; print('uart ready'); print('diagnostic', file=sys.stderr); sys.exit(7)"]
                if state == "startup failure":
                    command = [str(Path(temporary) / "no-executable")]
                elif state == "timeout":
                    command[-1] = "import time; print('uart ready'); time.sleep(30)"
                run = evidence(command, "fixture")
                if state == "startup failure":
                    with self.assertRaises(OSError):
                        run.start(command, stdout=subprocess.PIPE)
                else:
                    with run.start(command, stdout=subprocess.PIPE) as process:
                        run.assertion("ready")
                        if state == "timeout":
                            # Consume the ready line before simulating the timeout.
                            line = process.stdout.readline()
                            (run.directory / "uart.log").write_bytes(line)
                            process.kill()
                            process.wait(timeout=5)
                        else:
                            run.capture(process.stdout, lambda _: None)
                            process.wait(timeout=5)
                        run.missing(state == "guest exit")
                        run.finish(process, RuntimeError("Missing next assertion"), state == "timeout")
                    self.assertIn("uart ready", (run.directory / "uart.log").read_text())
                status = json.loads((run.directory / "result.json").read_text())
                self.assertEqual(status["status"], state)
                self.assertEqual(status["fixture_sha256"], "abc")
                self.assertEqual(status["argv"], command)
                self.assertTrue((run.directory / "qemu.stderr.log").is_file())
                self.assertEqual(status["last_assertion"], None if state == "startup failure" else "ready")


class BenchmarkTest(unittest.TestCase):
    def test_only_matching_profiles_can_supply_a_budget(self):
        tool = runpy.run_path(str(ROOT / "scripts/release-metrics.py"))
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for label, median in (("baseline", 100), ("candidate", 125)):
                path = root / label / "aarch64/io-baseline.json"
                path.parent.mkdir(parents=True)
                path.write_text(json.dumps({"target": "aarch64", "qemu": "fixture", "cpus": 4,
                    "environment": {"accelerator": "tcg", "available_host_cpus": 4,
                                    "guest_cpu": "cortex-a76", "workload_revision": "fixture"},
                    "tls_handshake": {}, "metrics": {"v7-read": {"median_us": median, "samples_us": [median]}}}))
            def comparison():
                return next(row for row in tool["compare"](root / "candidate", root / "baseline", 20)
                            if row["workload"] == "v7-read")
            self.assertEqual(comparison()["status"], "regression")
            for field, value in (("accelerator", "whpx"), ("available_host_cpus", 2),
                                 ("guest_cpu", "cortex-a53"), ("workload_revision", "new")):
                previous = json.loads(path.read_text())
                changed = {**previous, "environment": {**previous["environment"], field: value}}
                path.write_text(json.dumps(changed))
                self.assertEqual(comparison()["status"], "incompatible configuration or workload")
                path.write_text(json.dumps(previous))
