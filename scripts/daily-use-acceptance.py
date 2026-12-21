"""Prepare or record an independent Pi 5 daily-use acceptance run."""

import argparse
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import runpy
import tempfile

PI = runpy.run_path(str(Path(__file__).with_name("pi5-acceptance.py")))
SHA = PI["MANIFEST"]["sha"]
MIN_DURATION_SECONDS = 2 * 60 * 60
CHECKS = {
    "install": "Flash the candidate on a spare USB drive. Boot it and capture matching readback and mounted kernel hashes.",
    "setup": "Create an account through setup. Restart during setup, resume, and enter the authenticated HDMI desktop.",
    "files": "Browse to the home directory in Files. Open a new document and capture the directory view.",
    "edit": "Save a unique line with the editor. Reopen the document and record its SHA-256.",
    "network": "Connect using the saved network profile and fetch an HTTP fixture from a second device.",
    "update": "Apply the signed release trial and record the resulting slot and sequence after reboot.",
    "restore": "Restore a verified backup and confirm the edited file and preferences match the recorded hashes.",
    "soak": "Use the desktop, USB input, files, networking and applications for at least two hours; capture periodic observations and a final resource/storage check.",
}


def review(candidate, manifest_sha, producer, reviewer, cases, base, started_at=None, finished_at=None):
    base = base.resolve(strict=True)
    results, errors = {}, []
    if (not producer or not reviewer or not producer.strip() or not reviewer.strip() or
            reviewer.strip().casefold() == producer.strip().casefold()):
        errors.append("Daily use requires a different operator")
    if not isinstance(cases, dict) or set(cases)-CHECKS.keys():
        raise ValueError("Unexpected daily-use case keys")
    duration = 0
    try:
        start, finish = datetime.fromisoformat(started_at), datetime.fromisoformat(finished_at)
        now = datetime.now(timezone.utc)
        if start.tzinfo is None or finish.tzinfo is None or start > finish or finish > now + timedelta(minutes=5):
            raise ValueError("invalid session time range")
        duration = int((finish-start).total_seconds())
        if duration < MIN_DURATION_SECONDS:
            errors.append("Daily use requires at least two hours of recorded elapsed session time")
    except (TypeError, ValueError):
        errors.append("Daily use requires timezone-aware start and finish timestamps")
    seen = set()
    for name in CHECKS:
        case = cases.get(name, {})
        status = case.get("status", "PENDING")
        notes = case.get("notes", "").strip()
        if status not in ("PASS", "FAIL", "PENDING"):
            raise ValueError(f"{name}: invalid status")
        evidence = []
        for raw in case.get("evidence", []):
            path = (base / raw).resolve(strict=True)
            if not path.is_relative_to(base) or not path.is_file() or path.stat().st_size == 0:
                raise ValueError(f"{name}: evidence must be a nonempty file under the capture directory")
            digest = SHA(path)
            if digest in seen:
                raise ValueError(f"{name}: duplicate evidence")
            seen.add(digest)
            evidence.append({"file": path.relative_to(base).as_posix(), "sha256": digest})
        if name == "soak" and len(evidence) < 3:
            errors.append("soak: at least three distinct periodic captures required")
        if status != "PASS" or not evidence or not notes:
            errors.append(f"{name}: {status} or missing observation/evidence")
        results[name] = {"status": status, "notes": notes, "evidence": evidence}
    return {"verdict": "BLOCKED" if errors else "DAILY USE PASSED",
            "created_at": datetime.now(timezone.utc).isoformat(), "candidate": candidate,
            "release_manifest": {"sha256": manifest_sha}, "producer": producer, "operator": reviewer,
            "host_id": PI["host_id"](), "started_at": started_at, "finished_at": finished_at,
            "duration_seconds": duration, "checks": results, "errors": errors}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("prepare", "review"))
    parser.add_argument("archive", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--producer", required=True)
    parser.add_argument("--operator")
    parser.add_argument("--observations", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.mode == "review" and (not args.operator or not args.observations):
        parser.error("Review requires --operator and --observations")
    args.output.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(dir=args.output) as tmp:
            release = PI["MANIFEST"]["verify"](args.archive, args.manifest, "pi5", Path(tmp))
        candidate, sha = PI["identity"](release), SHA(args.manifest)
        if args.mode == "prepare":
            document = {"candidate": candidate, "manifest_sha256": sha, "producer": args.producer.strip().casefold(),
                        "started_at": None, "finished_at": None,
                        "checks": {name: {"status": "PENDING", "notes": "", "evidence": []} for name in CHECKS}}
            with (args.output / "observations.json").open("x", encoding="utf-8") as stream:
                json.dump(document, stream, indent=2)
                stream.write("\n")
            lines = ["# Independent daily-use acceptance", "", f"Archive SHA-256 `{candidate['archive']['sha256']}`",
                     f"Image SHA-256 `{candidate['image']['sha256']}`", "",
                     "Use a separate operator. Follow docs/pi5-release-handoff.md for flash and recovery.",
                     "Record UTC start and finish times spanning at least two hours in observations.json.",
                     "Record failures and attach distinct captures for each step. Keep credentials out of captures.", ""]
            lines += [f"- **{name}** {instruction}" for name, instruction in CHECKS.items()]
            (args.output / "checklist.md").write_text("\n".join(lines)+"\n", encoding="utf-8")
            return 0
        observations = args.observations.resolve(strict=True)
        document = json.loads(observations.read_text(encoding="utf-8-sig"))
        producer = args.producer.strip().casefold()
        if (document.get("candidate") != candidate or document.get("manifest_sha256") != sha or
                document.get("producer") != producer):
            raise ValueError("Observations belong to a different candidate or producer")
        report = review(candidate, sha, producer, args.operator.strip().casefold(), document["checks"],
                        observations.parent, document.get("started_at"), document.get("finished_at"))
        (args.output / "daily-use.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
        lines = [f"# Daily-use acceptance — {report['verdict']}", "",
                 f"Archive SHA-256 `{candidate['archive']['sha256']}`", ""]
        lines += [f"- **{name} {case['status']}** {case['notes']}" for name, case in report["checks"].items()]
        lines += ["", *[f"- {error}" for error in report["errors"]]]
        (args.output / "daily-use.md").write_text("\n".join(lines)+"\n", encoding="utf-8")
    except (OSError, ValueError, TypeError, KeyError, AttributeError) as error:
        parser.exit(2, f"Daily-use evidence: {error}\n")
    print(report["verdict"])
    return int(bool(report["errors"]))


if __name__ == "__main__":
    raise SystemExit(main())
