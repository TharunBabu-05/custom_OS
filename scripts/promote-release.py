"""Generate a release verdict and handoff from matching qualification reports."""

import argparse
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import re
import runpy
import tempfile
from zipfile import BadZipFile

SCRIPTS = Path(__file__).resolve().parent
PI = runpy.run_path(str(SCRIPTS / "pi5-acceptance.py"))
CI = runpy.run_path(str(SCRIPTS / "release-qualification.py"))
DAILY = runpy.run_path(str(SCRIPTS / "daily-use-acceptance.py"))
INSTALL = {
    "pi5": "Flash the verified A/B image to a dedicated USB drive. Follow docs/pi5-release-handoff.md.",
    "aarch64": "Boot the matching AArch64 kernel and disk with QEMU virt.",
    "riscv64": "Boot the matching RV64 kernel and disk with QEMU virt.",
    "x86_64": "Boot the matching x86_64 kernel and disk with the release QEMU launcher.",
}


def evidence(paths, kind, now, errors):
    if len(paths) != 1:
        errors.append(f"{kind}: expected one report, found {len(paths)}")
        return {}
    try:
        row = json.loads(paths[0].read_text(encoding="utf-8-sig"))
        if not isinstance(row, dict):
            raise ValueError("report must be a JSON object")
        at = datetime.fromisoformat(row["created_at"])
        if at.tzinfo is None or not now-timedelta(days=30) <= at <= now+timedelta(minutes=5):
            raise ValueError("stale or future report")
        return row
    except (OSError, ValueError, TypeError, KeyError) as error:
        errors.append(f"{kind}: {error}")
        return {}


def evaluate(candidate, manifest_sha, ci, physical, replay, producer, errors):
    for kind, row in (("CI", ci), ("Physical", physical), ("Replay", replay)):
        if not row:
            errors.append(f"{kind}: required report missing")
    targets = {}
    rows = ci.get("targets", {})
    pi = rows.get("pi5", {})
    if ci:
        if (ci.get("verdict") != "QUALIFIED (QEMU and host)" or ci.get("errors") != [] or
                any(ci.get("jobs", {}).get(job) != "success" for job in CI["REQUIRED_JOBS"])):
            errors.append("CI: required jobs or qualification failed")
        if (ci.get("source") != candidate["source"] or
                ci.get("source_revision") != candidate["source"]["revision"] or
                candidate["source"]["working_tree_modified"] or
                pi.get("archive") != candidate["archive"] or
                pi.get("image", {}).get("sha256") != candidate["image"]["sha256"] or
                pi.get("manifest_sha256") != manifest_sha or
                not re.fullmatch(r"[0-9a-f]{64}", ci.get("sdk_sha256") or "")):
            errors.append("CI: candidate source, archive, image or manifest differs")
    for name, installation in INSTALL.items():
        row = rows.get(name, {})
        checks = row.get("correctness", {})
        required = CI["required_checks"](name)
        pending = [check for check, status in required.items() if checks.get(check) != status]
        if ci and (pending or not row.get("archive", {}).get("sha256") or not row.get("image", {}).get("sha256")):
            errors.append(f"{name}: incomplete CI correctness or artifact identity")
        targets[name] = {"installation": installation, "archive": row.get("archive"), "image": row.get("image"),
                         "ci_checks": checks, "pending": pending}

    for kind, row in (("Physical", physical), ("Replay", replay)):
        if row and (row.get("candidate") != candidate or
                    row.get("release_manifest", {}).get("sha256") != manifest_sha):
            errors.append(f"{kind}: candidate or manifest differs")
    hardware = {task: physical.get("checks", {}).get(task, {}).get("status", "PENDING")
                for task in ("206", "207", "208", "209")}
    if physical and (physical.get("verdict") != "PHYSICAL CHECKS PASSED" or
                     physical.get("flash_readback", {}).get("sha256") != candidate["image"]["sha256"]):
        errors.append("Physical: complete qualification and matching flash readback required")
    for task, status in hardware.items():
        if status != "PASS":
            errors.append(f"Physical {task}: {status}")
    if replay:
        if (replay.get("verdict") != "ARTIFACT REPLAY PASSED" or replay.get("verified_target") != "pi5" or
                replay.get("restored_sha256") != candidate["image"]["sha256"] or
                any(replay.get("checks", {}).get(check) != "PASS" for check in
                    ("archive", "factory_image", "backup_restore", "signed_install_qemu"))):
            errors.append("Replay: verified archive, exact restore and signed install required")
        host = replay.get("replay_host_id", "")
        if not isinstance(host, str) or not re.fullmatch(r"[0-9a-f]{64}", host) or host == producer:
            errors.append("Replay: a different host identity is required")
    targets["pi5"]["physical_checks"] = hardware
    return {"verdict": "BLOCKED" if errors else "PROMOTABLE", "candidate": candidate,
            "manifest_sha256": manifest_sha, "sdk_sha256": ci.get("sdk_sha256"),
            "targets": targets, "errors": errors}


def markdown(report):
    title = "OurOS 1.0 preview handoff" if "preview" in report else "OurOS release handoff"
    lines = [f"# {title} — {report['verdict']}", "",
             f"Source revision `{report['candidate']['source']['revision']}`", ""]
    if "preview" in report:
        lines += [f"- Pi 5 candidate archive SHA-256 `{report['candidate']['archive']['sha256']}`",
                  f"- Pi 5 candidate image SHA-256 `{report['candidate']['image']['sha256']}`",
                  f"- Independent daily use · {report['preview']['daily_use']}",
                  f"- Version upgrade ? {report['preview']['version_upgrade']}",
                  f"- Guided installation ? {report['preview']['installation']}",
                  "- Installation, physical checks and recovery · docs/pi5-release-handoff.md", ""]
    for name, row in report["targets"].items():
        lines += [f"## {name}", "", row["installation"], ""]
        for label in ("archive", "image"):
            digest = (row[label] or {}).get("sha256", "unavailable")
            lines.append(f"- {label.capitalize()} SHA-256 `{digest}`")
        checks = dict(row["ci_checks"])
        checks.update({name: checks.get(name, "PENDING") for name in row["pending"]})
        checks.update({f"Physical task {key}": status for key, status in row.get("physical_checks", {}).items()})
        lines.extend(f"- {key} · {value}" for key, value in sorted(checks.items()))
        lines.append("")
    if report["errors"]:
        lines += ["## Promotion blockers", "", *[f"- {error}" for error in report["errors"]], ""]
    return "\n".join(lines)


def valid_upgrade(upgrade, candidate, manifest):
    if (not upgrade or upgrade.get("verdict") != "VERSION UPGRADE PASSED" or
            upgrade.get("candidate") != candidate or upgrade.get("release_manifest", {}).get("sha256") != manifest):
        return False
    old = upgrade.get("old", {})
    previous = old.get("source", {})
    if (not re.fullmatch(r"[0-9a-f]{40}", previous.get("revision", "")) or
            previous.get("revision") == candidate["source"]["revision"] or previous.get("working_tree_modified") is not False):
        return False
    boots = upgrade.get("boots", [])
    phases = (("stage", "1", old), ("commit", "4", candidate), ("stage-failure", "4", candidate),
              ("watchdog", "1", old), ("recovered", "4", candidate))
    if len(boots) != len(phases):
        return False
    seen = set()
    for boot, (phase, partition, release) in zip(boots, phases):
        digest = boot.get("capture_sha256", "")
        kernel = release.get("boot_kernels", {}).get("1")
        if (not re.fullmatch(r"[0-9a-f]{64}", digest) or digest in seen or not kernel or
                boot.get("phase") != phase or boot.get("partition") != partition or
                boot.get("kernel_sha256") != kernel or boot.get("revision") != release["source"]["revision"]):
            return False
        seen.add(digest)
    return True


def qualify_preview(report, ci, daily, upgrade=None, installation=None):
    errors = report["errors"]
    reproducible = {target: ci.get("targets", {}).get(target, {}).get("reproducibility", "PENDING")
                    for target in INSTALL}
    for target, status in reproducible.items():
        if status != "PASS":
            errors.append(f"Preview reproducibility {target}: {status}")
    if not daily:
        errors.append("Preview daily use: required report missing")
    else:
        rows = daily.get("checks", {})
        if (daily.get("verdict") != "DAILY USE PASSED" or daily.get("errors") != [] or
                daily.get("candidate") != report["candidate"] or
                daily.get("release_manifest", {}).get("sha256") != report["manifest_sha256"] or
                not daily.get("producer", "").strip() or not daily.get("operator", "").strip() or
                daily["producer"].strip().casefold() == daily["operator"].strip().casefold() or
                not isinstance(daily.get("duration_seconds"), int) or daily["duration_seconds"] < DAILY["MIN_DURATION_SECONDS"] or
                set(rows) != set(DAILY["CHECKS"]) or len(rows.get("soak", {}).get("evidence", [])) < 3 or any(row.get("status") != "PASS" or
                    not row.get("notes") or not row.get("evidence") for row in rows.values())):
            errors.append("Preview daily use: exact candidate and complete independent observations required")
    if not valid_upgrade(upgrade, report["candidate"], report["manifest_sha256"]):
        errors.append("Preview version upgrade: matching two-version physical upgrade and fallback required")
    if (not installation or installation.get("status") != "READBACK VERIFIED" or
            installation.get("transport") not in ("USB", "SD", "MMC", "NVMe", 7, 12, 13, 17) or
            installation.get("profile") != "pi5-ab" or not installation.get("target_id") or
            installation.get("image_sha256") != report["candidate"]["image"]["sha256"] or
            installation.get("manifest_sha256") != report["manifest_sha256"] or
            installation.get("source") != report["candidate"]["source"]):
        errors.append("Preview installation: matching signed physical target readback required")
    report["preview"] = {"daily_use": daily.get("verdict", "PENDING"), "reproducibility": reproducible,
                         "version_upgrade": (upgrade or {}).get("verdict", "PENDING"),
                         "installation": (installation or {}).get("status", "PENDING")}
    report["verdict"] = "BLOCKED" if errors else "PROMOTABLE"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("manifest", type=Path)
    for name in ("ci", "physical", "replay"):
        parser.add_argument("--"+name, type=Path, action="append", default=[])
    parser.add_argument("--producer-host-id", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--preview", action="store_true")
    parser.add_argument("--daily-use", type=Path, action="append", default=[])
    parser.add_argument("--version-upgrade", type=Path, action="append", default=[])
    parser.add_argument("--installation", type=Path, action="append", default=[])
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{64}", args.producer_host_id):
        parser.error("provide the producer's replay host ID")
    try:
        args.output.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.output) as work:
            release = PI["MANIFEST"]["verify"](args.archive, args.manifest, "pi5", Path(work))
        errors = []
        now = datetime.now(timezone.utc)
        reports = [evidence(getattr(args, kind), kind.upper(), now, errors)
                   for kind in ("ci", "physical", "replay")]
        report = evaluate(PI["identity"](release), PI["MANIFEST"]["sha"](args.manifest),
                          *reports, args.producer_host_id, errors)
        if args.preview:
            daily = evidence(args.daily_use, "DAILY USE", now, errors)
            upgrade = evidence(args.version_upgrade, "VERSION UPGRADE", now, errors)
            installation = evidence(args.installation, "INSTALLATION", now, errors)
            qualify_preview(report, reports[0], daily, upgrade, installation)
        (args.output / "promotion.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
        (args.output / "handoff.md").write_text(markdown(report), encoding="utf-8")
    except (OSError, ValueError, TypeError, KeyError, AttributeError, BadZipFile) as error:
        parser.exit(2, f"Release promotion: {error}\n")
    print(report["verdict"])
    return int(bool(report["errors"]))


if __name__ == "__main__":
    raise SystemExit(main())
