"""Qualify one release from the verified CI artifacts for the exact source revision."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import runpy

SCRIPTS = Path(__file__).resolve().parent
RELEASE = runpy.run_path(str(SCRIPTS / "verify-release-set.py"))
METRICS = runpy.run_path(str(SCRIPTS / "release-metrics.py"))
TOOLS = RELEASE["TOOLS"]
REQUIRED_JOBS = (
    "documentation-evidence", "linux-native", "windows-fixtures", "windows-qemu",
    "traces-performance-reproducibility", "clang-sanitizers", "release-target", "release-interchange",
)
APP_CHECKS = (
    "SDK build", "Signed application delivery", "zlib build", "Signed zlib service",
    "Three-target SDK contract", "Portable application profile",
)


def required_checks(target):
    checks = dict.fromkeys(("Build", "ZIP and manifest", "Offline fsck", "Backup restore"), "PASS")
    if target == "pi5":
        checks["Signed A/B recovery"] = "PASS"
    else:
        checks.update(dict.fromkeys(("Shell", "Exec", "Fork", "Pipeline", "Persistent data",
                                     "Prior release upgrade", "I/O baseline"), "PASS"))
        checks["Descriptor readiness"] = {
            "aarch64": "PASS", "riscv64": "PASS (TCP, pipe, file)",
            "x86_64": "PASS (socket event smoke)",
        }[target]
        if target == "aarch64":
            checks.update(dict.fromkeys(("OurHV operations", "Staged signed install",
                                         "Shared mapping durability"), "PASS"))
    return checks


def read_one(directory, target, filename):
    matches = list(directory.glob(f"**/{target}/{filename}"))
    if len(matches) != 1:
        raise ValueError(f"expected exactly one {filename}, found {len(matches)}")
    path = matches[0]
    return path, json.loads(path.read_text(encoding="utf-8-sig"))


def qualify(directory, sdk, revision, jobs):
    report = {"source_revision": revision, "created_at": datetime.now(timezone.utc).isoformat(),
              "jobs": {}, "targets": {},
              "physical_pi5": {"status": "Pending hardware", "procedure": "docs/pi5-release-handoff.md"}}
    errors = report["errors"] = []
    for job in REQUIRED_JOBS:
        result = jobs.get(job, {}).get("result", "missing")
        report["jobs"][job] = result
        if result != "success":
            errors.append(f"{job}: {result}")
    source = None
    release_set = None
    try:
        release_set = RELEASE["verify_set"](directory, sdk)
        source = release_set["source"]
        report["source"] = source
        report["sdk_sha256"] = release_set["sdk_sha256"]
        if source["revision"] != revision or source["working_tree_modified"]:
            errors.append("Release sources differ from the clean requested revision")
    except (OSError, ValueError, TypeError, KeyError) as error:
        errors.append(f"Release set: {error}")

    for target in TOOLS["TARGETS"]:
        row = report["targets"][target] = {}
        try:
            _, result = read_one(directory, target, "result.json")
            sidecar, manifest = read_one(directory, target, "*.manifest.json")
            row["correctness"] = result["checks"]
            row["toolchain"] = manifest["provenance"]["toolchain"]
            row["profile"] = manifest["provenance"]["profile"]
            row["filesystem"] = manifest["filesystem"]
            row["archive"] = manifest["archive"]
            row["image"] = manifest["payloads"][manifest["disk"]]
            row["manifest_sha256"] = TOOLS["sha"](sidecar)
            if release_set and (release_set["targets"][target] != manifest["archive"] or
                                release_set["manifests"][target] != row["manifest_sha256"]):
                errors.append(f"{target}: evidence manifest differs from the verified release")
            _, reproduction = read_one(directory, target, "reproducibility.json")
            comparison = reproduction[target]
            row["reproducibility"] = comparison["outcome"]
            if (comparison["outcome"] != "PASS" or comparison["mismatches"] or
                    comparison["release_archive"] != manifest["archive"] or
                    comparison["first"]["source"] != manifest["source"] or
                    comparison["second"]["source"] != manifest["source"]):
                errors.append(f"{target}: missing matching independent builds")
            if (result["target"] != target or result.get("source") != manifest["source"] or
                    result.get("archive") != manifest["archive"] or
                    result.get("manifest_sha256") != TOOLS["sha"](sidecar)):
                errors.append(f"{target}: correctness evidence belongs to a different artifact")
            required = required_checks(target)
            if result["outcome"] != "PASS" or any(result["checks"].get(name) != status
                                                  for name, status in required.items()):
                errors.append(f"{target}: required correctness checks did not pass")
            if target == "aarch64":
                _, apps = read_one(directory, target, "qualification.json")
                row["applications"] = apps
                if apps.get("archive_sha256") != manifest["archive"]["sha256"] or any(
                        apps.get(check) != "success" for check in APP_CHECKS):
                    errors.append(f"{target}: application qualification failed or is incomplete")
            if target != "pi5":
                profile = METRICS["load"](directory, target)
                if (profile is None or not source or profile["revision"] != revision or
                        profile["inputs_sha256"] != source["inputs_sha256"] or
                        profile.get("archive_sha256") != manifest["archive"]["sha256"]):
                    raise ValueError(f"{target}: benchmark source or profile missing")
                row["benchmark"] = profile
                environment = profile.get("environment", {})
                required_profile = ("qemu", "qemu_sha256", "host_cpu", "host_platform", "available_host_cpus",
                                    "guest_machine", "guest_cpu", "guest_cpus", "guest_memory",
                                    "accelerator", "workload_revision")
                if not all(environment.get(key) for key in required_profile):
                    errors.append(f"{target}: incomplete benchmark environment")
                for name in ("v7-read", "scheduler-child-roundtrip"):
                    metric = profile["metrics"].get(name, {})
                    try:
                        METRICS["samples"](metric, "median_us")
                    except (ValueError, KeyError, TypeError):
                        errors.append(f"{target}: missing valid latency samples for {name}")
        except (OSError, ValueError, KeyError, TypeError) as error:
            errors.append(f"{target}: {error}")
    report["verdict"] = "UNQUALIFIED" if errors else "QUALIFIED (QEMU and host)"
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("report", type=Path)
    parser.add_argument("--sdk", type=Path)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--jobs", type=Path, required=True)
    args = parser.parse_args()
    jobs = json.loads(args.jobs.read_text(encoding="utf-8-sig"))
    archives = [args.sdk] if args.sdk else list(args.directory.rglob("OurOS-SDK-v1.zip"))
    if len(archives) == 1:
        report = qualify(args.directory, archives[0], args.revision, jobs)
    else:
        job_status = {job: jobs.get(job, {}).get("result", "missing") for job in REQUIRED_JOBS}
        report = {"source_revision": args.revision,
                  "created_at": datetime.now(timezone.utc).isoformat(),
                  "jobs": job_status,
                  "targets": {},
                  "physical_pi5": {"status": "Pending hardware", "procedure": "docs/pi5-release-handoff.md"},
                  "errors": [f"Expected one SDK artifact, found {len(archives)}"] + [
                      f"{job}: {state}" for job, state in job_status.items() if state != "success"],
                  "verdict": "UNQUALIFIED"}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"Release qualification: {report['verdict']}")
    for error in report["errors"]:
        print(f"- {error}")
    return bool(report["errors"])


if __name__ == "__main__":
    raise SystemExit(main())
