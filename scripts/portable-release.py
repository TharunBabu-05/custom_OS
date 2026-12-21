"""Generate profile channels, record physical workloads and gate portable publication."""
import argparse
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import re
import runpy

ROOT = Path(__file__).resolve().parents[1]
VERIFY = runpy.run_path(str(ROOT / "scripts/verify-release-set.py"))
PI = runpy.run_path(str(ROOT / "scripts/pi5-acceptance.py"))
SHA = VERIFY["TOOLS"]["sha"]
POLICY = json.loads((ROOT / "boards/release-policy.json").read_text(encoding="utf-8"))


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def write(path, value):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def inventory(directory, sdk):
    verified = VERIFY["verify_set"](directory, sdk)
    targets = {}
    for sidecar in sorted(directory.rglob("*.manifest.json")):
        manifest = read(sidecar)
        target = manifest["target"]
        profile = POLICY["targets"][target]
        profile_path = ROOT / "boards/profiles" / (profile["profile"]+".json")
        targets[target] = {"policy": profile, "profile_sha256": SHA(profile_path),
                           "compatibility": read(profile_path),
                           "archive": manifest["archive"], "manifest_sha256": SHA(sidecar),
                           "image": manifest["payloads"][manifest["disk"]],
                           "source": manifest["source"], "provenance": manifest["provenance"],
                           "native_boot": manifest["native_boot"], "filesystem": manifest["filesystem"]}
    return {"schema": 1, "source": verified["source"], "sdk_sha256": verified["sdk_sha256"],
            "targets": targets, "policy": POLICY}


def workload_template(candidate, name, target):
    spec = POLICY["physical_workloads"][name]
    if target not in spec["targets"]:
        raise ValueError("Target differs from workload requirements")
    return {"schema": 1, "workload": name, "target": target, "candidate": candidate["targets"][target],
            "operator": "", "board": "", "firmware": "", "started_at": None, "finished_at": None,
            "checks": {key: {"status": "PENDING", "notes": "", "evidence": []} for key in spec["checks"]}}


def physical(candidate, path):
    row = read(path)
    expected = workload_template(candidate, row["workload"], row["target"])
    if row["candidate"] != expected["candidate"] or set(row["checks"]) != set(expected["checks"]):
        raise ValueError("Physical workload differs from candidate or required checks")
    if any(not isinstance(row.get(k), str) or not row[k].strip() for k in ("operator", "board", "firmware")):
        raise ValueError("Missing physical operator, board or firmware")
    start, finish = (datetime.fromisoformat(row[k]) for k in ("started_at", "finished_at"))
    now = datetime.now(timezone.utc)
    if not start.tzinfo or not finish.tzinfo or not timedelta(hours=2) <= finish-start or not now-timedelta(days=30) <= finish <= now+timedelta(minutes=5):
        raise ValueError("Requires a recent two-hour physical workload")
    seen = set()
    base = path.parent.resolve()
    for name, check in row["checks"].items():
        if check["status"] != "PASS" or not check["evidence"] or not check.get("notes", "").strip():
            raise ValueError(f"{name}: missing passing observation")
        for evidence in check["evidence"]:
            file = (base / evidence["file"]).resolve(strict=True)
            if not file.is_relative_to(base) or not file.is_file() or not file.stat().st_size:
                raise ValueError("Invalid physical capture path")
            digest = SHA(file)
            if digest != evidence["sha256"] or digest in seen:
                raise ValueError("Capture digest differs or reused")
            seen.add(digest)
    return row["workload"]


def gate(candidate, promotion, producer, replay, observations):
    errors = []
    if candidate["source"]["working_tree_modified"]:
        errors.append("Candidate sources are modified")
    if (promotion.get("verdict") != "PROMOTABLE" or promotion.get("errors") != [] or
            promotion.get("candidate", {}).get("source") != candidate["source"] or
            promotion.get("manifest_sha256") != candidate["targets"]["pi5"]["manifest_sha256"] or
            promotion.get("sdk_sha256") != candidate["sdk_sha256"] or
            promotion.get("preview", {}).get("reproducibility") != dict.fromkeys(candidate["targets"], "PASS") or
            any(promotion.get("preview", {}).get(key) != value for key, value in
                {"daily_use": "DAILY USE PASSED", "version_upgrade": "VERSION UPGRADE PASSED",
                 "installation": "READBACK VERIFIED"}.items())):
        errors.append("Matching preview promotion and reproducibility required")
    for target, row in candidate["targets"].items():
        approved = promotion.get("targets", {}).get(target, {})
        if approved.get("archive") != row["archive"] or (approved.get("image") or {}).get("sha256") != row["image"]["sha256"]:
            errors.append(f"{target}: promotion artifact differs")
    host = replay.get("host_id", "")
    if (replay.get("inventory") != candidate or not isinstance(host, str) or not re.fullmatch(r"[0-9a-f]{64}", host) or
            not re.fullmatch(r"[0-9a-f]{64}", producer or "") or host == producer or
            replay.get("producer_host_id") != producer):
        errors.append("Independent exact-inventory replay required")
    passed = set()
    for path in observations:
        try:
            name = physical(candidate, path)
            if name in passed:
                raise ValueError("Duplicate workload")
            passed.add(name)
        except (OSError, ValueError, TypeError, KeyError) as error:
            errors.append(f"{path.name}: {error}")
    for name in sorted(POLICY["physical_workloads"].keys()-passed):
        errors.append(f"{name}: physical workload pending")
    now = datetime.now(timezone.utc)
    return {"verdict": "BLOCKED" if errors else "PORTABLE RELEASE QUALIFIED",
            "source": candidate["source"], "errors": errors, "physical_workloads": sorted(passed),
            "supported_from": None if errors else now.date().isoformat(),
            "supported_until": None if errors else (now+timedelta(days=POLICY["support_days"])).date().isoformat()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("inventory", "replay", "prepare", "gate"))
    parser.add_argument("directory", type=Path)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--candidate", type=Path)
    parser.add_argument("--workload", choices=POLICY["physical_workloads"])
    parser.add_argument("--target", choices=POLICY["targets"])
    parser.add_argument("--promotion", type=Path)
    parser.add_argument("--replay", type=Path)
    parser.add_argument("--producer", help="Host ID reported by the producer inventory")
    parser.add_argument("--observations", type=Path, action="append", default=[])
    args = parser.parse_args()
    current = inventory(args.directory, args.sdk)
    if args.mode == "inventory":
        result = {"host_id": PI["host_id"](), "inventory": current}
    elif args.mode == "replay":
        producer = read(args.candidate)
        if producer["inventory"] != current or producer["host_id"] == PI["host_id"]():
            raise ValueError("Replay requires matching artifacts on a different host")
        result = {"host_id": PI["host_id"](), "producer_host_id": producer["host_id"], "inventory": current}
    elif args.mode == "prepare":
        result = workload_template(current, args.workload, args.target)
    else:
        result = gate(current, read(args.promotion) if args.promotion else {}, args.producer,
                      read(args.replay) if args.replay else {}, args.observations)
    write(args.output, result)
    print(result.get("verdict", "PASS"))
    return int(result.get("verdict") == "BLOCKED")


if __name__ == "__main__":
    raise SystemExit(main())
