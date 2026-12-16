"""Exercise offline release provenance, failure capture and metric comparison."""
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
from unittest.mock import patch
from zipfile import ZipFile

import release_diagnostics as diagnostics

SCRIPTS = Path(__file__).resolve().parent
RELEASE = runpy.run_path(str(SCRIPTS / "verify-release-set.py"))
METRICS = runpy.run_path(str(SCRIPTS / "release-metrics.py"))
GUEST = runpy.run_path(str(SCRIPTS / "test-release-qemu.py"))["ReleaseGuest"]


def rejected(directory, sdk_path, expected):
    try:
        RELEASE["verify_set"](directory, sdk_path)
    except ValueError as error:
        if expected not in str(error):
            raise
    else:
        raise AssertionError(f"accepted {expected}")


def release_set(candidates, sdk_path, work):
    work.mkdir()
    for sidecar in candidates.glob("**/*.manifest.json"):
        record = json.loads(sidecar.read_text(encoding="utf-8"))
        if record["target"] not in RELEASE["TOOLS"]["TARGETS"]:
            continue
        shutil.copyfile(sidecar, work / sidecar.name)
        source = sidecar.with_name(record["archive"]["name"])
        shutil.copyfile(source, work / source.name)
    RELEASE["verify_set"](work, sdk_path)

    pi = next(path for path in work.glob("*.manifest.json")
              if json.loads(path.read_text(encoding="utf-8"))["target"] == "pi5")
    saved = pi.read_bytes()
    pi.unlink()
    rejected(work, sdk_path, "pi5: missing release sidecar")
    pi.write_bytes(saved)
    record = json.loads(saved)
    wrong = {**record, "source": {**record["source"], "revision": "0"*40}}
    pi.write_text(json.dumps(wrong), encoding="utf-8")
    rejected(work, sdk_path, "pi5: source snapshot mismatch")
    pi.write_bytes(saved)
    path = pi.with_name(record["archive"]["name"])
    other = next(p for p in work.glob("*.zip") if "RV64" in p.name)
    kept = path.with_suffix(".orig")
    path.rename(kept)
    shutil.copyfile(other, path)
    rejected(work, sdk_path, "pi5: ZIP SHA-256")
    path.unlink()
    kept.rename(path)

    with ZipFile(sdk_path) as original, ZipFile(work / "other-sdk.zip", "w") as replacement:
        sdk = json.loads(original.read("sdk.json"))
        member = "targets/aarch64/user.ld"
        content = original.read(member) + b"\n"
        sdk["sha256"][member] = RELEASE["hashlib"].sha256(content).hexdigest()
        for name in original.namelist():
            value = json.dumps(sdk) if name == "sdk.json" else content if name == member else original.read(name)
            replacement.writestr(name, value)
    rejected(work, work / "other-sdk.zip", "pi5: SDK target payloads differ")


def metrics(work):
    def write(directory, qemu, cpus, median, operations):
        output = work / directory / "aarch64"
        output.mkdir(parents=True, exist_ok=True)
        report = {"target": "aarch64", "qemu": qemu, "cpus": cpus, "tls_handshake": {},
                  "environment": {"accelerator": "tcg", "available_host_cpus": 4,
                                  "guest_cpu": "cortex-a76", "workload_revision": "fixture"},
                  "metrics": {"v7-read": {"operations": operations, "bytes": 4096,
                                           "samples_us": [median]*3, "median_us": median}}}
        (output / "io-baseline.json").write_text(json.dumps(report), encoding="utf-8")

    write("old", "QEMU fixture", 2, 100, 8)
    write("new", "QEMU fixture", 2, 111, 8)
    def rows():
        return METRICS["compare"](work / "new", work / "old", 10)
    def read():
        return next(row for row in rows() if row["workload"] == "v7-read")
    assert read()["status"] == "regression"
    assert any(row["status"] == "candidate missing" for row in rows())
    for qemu, cpus, operations in (("different", 2, 8), ("QEMU fixture", 1, 8), ("QEMU fixture", 2, 12)):
        write("new", qemu, cpus, 111, operations)
        assert read()["status"] == "incompatible configuration or workload"
    write("new", "QEMU fixture", 2, 108, 8)
    assert read()["status"] == "compared"


def failures(work):
    qemu = SCRIPTS.parent / ".dist/qemu/qemu-system-aarch64.exe"
    for stage in ("build", "boot", "acceptance"):
        output = work / stage
        output.mkdir(parents=True)
        with patch.dict(os.environ, {"OUROS_RELEASE_COMMANDS": str(output / "commands.jsonl")}):
            try:
                if stage == "build":
                    diagnostics.run([sys.executable, "-c", "import sys; sys.exit(7)"], output / "build.log")
                elif stage == "boot":
                    with GUEST(qemu, None, None, 0, output / "uart.log",
                               command=[qemu, "-machine", "ouros-invalid-fixture"]) as guest:
                        guest.wait("Kernel monitor ready", 5)
                else:
                    with GUEST(qemu, None, None, 0, output / "uart.log", command=[
                        sys.executable, "-c", "print('OurOS EL0 shell', flush=True)"
                    ]) as guest:
                        guest.wait("OurOS EL0 shell", 5)
                        guest.wait("expected acceptance result", 5)
            except (RuntimeError, subprocess.CalledProcessError) as error:
                assert isinstance(error, diagnostics.GuestBootError) == (stage == "boot")
                diagnostics.failure(output, "aarch64", stage, error)
            else:
                raise AssertionError(f"fixture did not fail at {stage}")
        report = json.loads((output / "failure.json").read_text(encoding="utf-8"))
        assert report["stage"] == stage and report["last_process"]["argv"]
        assert report["exit_status"] == (7 if stage == "build" else 1)
        assert any(name.endswith(".stderr.log") for name in report["logs"])
        if stage != "build":
            assert "uart.log" in report["logs"]
    assert "ouros-invalid-fixture" in (work / "boot/uart.stderr.log").read_text(encoding="utf-8")
    assert "OurOS EL0 shell" in (work / "acceptance/uart.log").read_text(encoding="utf-8")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        metrics(work / "metrics")
        failures(work / "failures")
        if len(sys.argv) == 3:
            release_set(Path(sys.argv[1]), Path(sys.argv[2]), work / "archives")
    print("PASS: release tooling rejects fixture failures, incompatible benchmarks and mismatched artifacts.")
