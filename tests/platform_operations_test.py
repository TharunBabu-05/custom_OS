import json
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HIL = runpy.run_path(str(ROOT / "scripts/hardware-runner.py"))
SUPPORT = runpy.run_path(str(ROOT / "scripts/read-support-bundle.py"))
METRICS = runpy.run_path(str(ROOT / "scripts/release-metrics.py"))
CATALOG = runpy.run_path(str(ROOT / "scripts/compatibility-catalog.py"))
REVISION = "0123456789abcdef0123456789abcdef01234567"


class PlatformOperationsTest(unittest.TestCase):
    def profile(self, name):
        return json.loads((ROOT / f"boards/profiles/{name}.json").read_text(encoding="utf-8"))

    def capture(self, name):
        row = self.profile(name)
        profile = "qemu_virt" if name == "aarch64-qemu-virt" else name
        lines = [f"Build commit={REVISION[:12]}",
                 f"PLATFORM_BOOT_V1 profile={profile} firmware={row['firmware'][0]} console=secret media={row['boot_media'][0]} table=secret",
                 *[f"PLATFORM_CHECK_V1 {check}={'REQUESTED' if check == 'shutdown' else 'PASS'}"
                   for check in row["required_checks"]],
                 *[f"PLATFORM_DEVICE_V1 bus={d['bus']} address=0x1234 vendor={d['vendor']:#x} "
                   f"device={d['device']:#x} driver={d['driver']}" for d in row["devices"]]]
        return row, lines

    def test_hardware_parser_binds_candidate_and_platform(self):
        for name in ("rpi5-header", "rv64-qemu-virt", "x86-64-qemu-pc", "aarch64-qemu-virt"):
            with self.subTest(name=name):
                row, lines = self.capture(name)
                raw = "\r\n".join(lines).encode()
                self.assertEqual(HIL["observe"](raw, row, REVISION, False)["boot_medium"], row["boot_media"][0])
                with self.assertRaises(ValueError):
                    HIL["observe"](raw, row, "a"*40, False)
                with self.assertRaises(ValueError):
                    HIL["observe"](raw.replace(b"timer-irq=PASS", b"timer-irq=FAIL"), row, REVISION, False)

    def test_support_projection_drops_secrets(self):
        for name in ("rpi5-header", "rv64-qemu-virt", "x86-64-qemu-pc", "aarch64-qemu-virt"):
            with self.subTest(name=name):
                row, capture = self.capture(name)
                bundle = SUPPORT["project"](row, capture + [
                    "password=secret WiFi key=secret -----BEGIN PRIVATE KEY-----",
                    "Crash summary v1 component=/data/secret pid=7 pc=0x1234 esr=0x94000000",
                    "Boot timing origin=kernel_entry counter_hz=1000",
                    "Boot stage timer elapsed_ticks=10 delta_ticks=4 status=ok",
                    "PLATFORM_DEVICE_V1 bus=pci address=0x1234 vendor=0x0 device=0x0 driver=secret",
                ])
                for forbidden in ("secret", "PRIVATE KEY", "0x1234", "0x94000000"):
                    self.assertNotIn(forbidden, json.dumps(bundle))
                self.assertEqual(len(bundle["devices"]), len(row["devices"]))
                self.assertEqual(bundle["boot_timeline"]["stages"]["timer"]["elapsed_ticks"], 10)
                if row["architecture"] == "aarch64":
                    self.assertEqual(bundle["crash_identifiers"][0]["value"], 37)
                with self.assertRaises(ValueError):
                    SUPPORT["project"](row, capture + capture)

    def test_benchmark_only_gates_matching_memory_profiles(self):
        with tempfile.TemporaryDirectory() as raw:
            base = Path(raw)
            previous = base / "previous"
            directory = previous / "aarch64"
            directory.mkdir(parents=True)
            report = {"target": "aarch64", "qemu": "qemu", "cpus": 2, "environment": {"host": "one"},
                      "metrics": {"idle-allocated-memory": {"median_bytes": 3, "samples_bytes": [3]}},
                      "tls_handshake": {}}
            (directory / "io-baseline.json").write_text(json.dumps(report), encoding="utf-8")
            rows = METRICS["compare"](previous, previous, 0)
            self.assertEqual(rows[0]["status"], "compared")
            newer = base / "newer" / "aarch64"
            newer.mkdir(parents=True)
            report["metrics"]["idle-allocated-memory"].update(median_bytes=4, samples_bytes=[4])
            (newer / "io-baseline.json").write_text(json.dumps(report), encoding="utf-8")
            self.assertEqual(METRICS["compare"](newer.parent, previous, 0)[0]["status"], "regression")
            report["environment"]["host"] = "two"
            (newer / "io-baseline.json").write_text(json.dumps(report), encoding="utf-8")
            self.assertEqual(METRICS["compare"](newer.parent, previous, 0)[0]["status"],
                             "incompatible configuration or workload")

    def test_catalog_matches_profile_and_evidence(self):
        generated = CATALOG["generate"](ROOT)
        self.assertEqual(generated, (ROOT / "docs/compatibility-catalog.md").read_text(encoding="utf-8"))
        self.assertIn("Historical physical UART on f385bb78c4a8", generated)
        self.assertIn("EEPROM revision unrecorded", generated)


if __name__ == "__main__":
    unittest.main()
