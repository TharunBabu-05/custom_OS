"""Validate board profiles and exact-revision evidence, or create a port scaffold."""

import argparse
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
TOKEN = r"[a-z0-9][a-z0-9_-]{0,63}"
SHA = r"[0-9a-f]{64}"
REVISION = r"[0-9a-f]{40}"
ARCHES = ("aarch64", "riscv64", "x86_64")
CHECKS = ("console", "allocator", "monotonic", "timer-irq", "page-permissions", "ipi", "shutdown")
FIELDS = {"schema", "id", "architecture", "machine", "firmware", "cpu_features", "minimum_ram_mib",
          "boot_media", "devices", "required_checks", "known_gaps", "evidence"}


def strings(row, field, pattern=None):
    entries = row[field]
    if (not isinstance(entries, list) or not entries or any(
            not isinstance(v, str) or not v.strip() or (pattern and not re.fullmatch(pattern, v))
            for v in entries) or len(entries) != len(set(entries))):
        raise ValueError(f"invalid {field}")


def validate(row, root=ROOT):
    if not isinstance(row, dict) or set(row) != FIELDS or type(row["schema"]) is not int or row["schema"] != 1:
        raise ValueError("invalid platform profile v1 fields")
    if row["architecture"] not in ARCHES:
        raise ValueError("unsupported architecture")
    for field in ("id", "machine"):
        if not isinstance(row[field], str) or not re.fullmatch(TOKEN, row[field]):
            raise ValueError(f"invalid {field}")
    for field in ("firmware", "cpu_features", "boot_media", "required_checks"):
        strings(row, field, TOKEN)
    strings(row, "known_gaps")
    strings(row, "evidence")
    if type(row["minimum_ram_mib"]) is not int or not 1 <= row["minimum_ram_mib"] <= 1048576:
        raise ValueError("invalid minimum RAM")
    checks = set(row["required_checks"])
    if checks - set(CHECKS) or set(CHECKS) - {"ipi"} - checks:
        raise ValueError("missing or unknown essential checks")
    seen = set()
    if not isinstance(row["devices"], list) or not row["devices"]:
        raise ValueError("at least one device ID is required")
    for device in row["devices"]:
        if not isinstance(device, dict) or set(device) != {"bus", "vendor", "device", "driver"}:
            raise ValueError("invalid device fields")
        if not all(isinstance(device[k], str) and re.fullmatch(TOKEN, device[k]) for k in ("bus", "driver")) or any(
                type(device[k]) is not int or not 0 <= device[k] <= 0xffffffff for k in ("vendor", "device")):
            raise ValueError("invalid device identity")
        identity = device["bus"], device["vendor"], device["device"]
        if identity in seen:
            raise ValueError("duplicate device identity")
        seen.add(identity)
    for entry in row["evidence"]:
        path = (root / entry).resolve()
        if Path(entry).is_absolute() or not path.is_relative_to(root.resolve()) or not path.is_file():
            raise ValueError(f"invalid evidence link {entry}")
    return row


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def validate_evidence(profile, manifest, base, revision, inputs):
    row = json.loads(profile.read_text(encoding="utf-8"))
    validate(row)
    if (not re.fullmatch(REVISION, revision) or not re.fullmatch(SHA, inputs) or
            manifest.get("schema") != 1 or manifest.get("revision") != revision or
            manifest.get("inputs_sha256") != inputs or manifest.get("profile") != row["id"] or
            manifest.get("profile_sha256") != digest(profile)):
        raise ValueError("evidence revision, source inputs or platform profile differ")
    results = manifest.get("checks", {})
    if any(results.get(check) != "PASS" for check in row["required_checks"]):
        raise ValueError("required platform check missing or incomplete")
    if manifest.get("firmware") not in row["firmware"] or manifest.get("boot_medium") not in row["boot_media"]:
        raise ValueError("evidence firmware or boot medium differs")
    ram = manifest.get("ram_mib")
    if type(ram) is not int or ram < row["minimum_ram_mib"]:
        raise ValueError("evidence has insufficient RAM")
    devices = manifest.get("devices", [])
    if any(device not in devices for device in row["devices"]):
        raise ValueError("required driver binding missing")
    for key in ("kernel_sha256", "image_sha256"):
        if not isinstance(manifest.get(key), str) or not re.fullmatch(SHA, manifest[key]):
            raise ValueError(f"invalid {key}")
    uart = manifest["uart"]
    captured = (base / uart["path"]).resolve(strict=True)
    if not captured.is_relative_to(base.resolve()) or digest(captured) != uart["sha256"]:
        raise ValueError("UART capture digest differs")
    body = captured.read_text(encoding="utf-8")
    stamps = re.findall(r"^Build commit=([0-9a-f]{7,40})(-dirty)?$", body, re.M)
    if (len(stamps) != 1 or not revision.startswith(stamps[0][0]) or
            type(manifest.get("working_tree_modified")) is not bool or
            bool(stamps[0][1]) != manifest["working_tree_modified"]):
        raise ValueError("UART build revision differs")
    for check in row["required_checks"]:
        expected = "REQUESTED" if check == "shutdown" else "PASS"
        if f"PLATFORM_CHECK_V1 {check}={expected}" not in body.splitlines():
            raise ValueError(f"UART capture lacks {check} observation")


def scaffold(profile, identity, destination):
    row = validate(json.loads(profile.read_text(encoding="utf-8")))
    if not re.fullmatch(TOKEN, identity):
        raise ValueError("invalid new profile ID")
    row["id"] = identity
    row["known_gaps"] = ["Port scaffold based on " + row["machine"] + ". Review every inherited assumption."]
    row["evidence"] = ["docs/platform-porting.md"]
    validate(row)
    destination.mkdir(parents=True, exist_ok=False)
    (destination / "profile.json").write_text(json.dumps(row, indent=2) + "\n", encoding="utf-8")
    firmware = {"machine": row["machine"], "bootargs": "ouros.startup=monitor ouros.bootslot=auto",
                "cpus": 2, "ram_mib": row["minimum_ram_mib"]}
    (destination / "firmware.json").write_text(json.dumps(firmware, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    validate_cmd = commands.add_parser("validate")
    validate_cmd.add_argument("profiles", nargs="+", type=Path)
    evidence = commands.add_parser("evidence")
    evidence.add_argument("profile", type=Path)
    evidence.add_argument("report", type=Path)
    evidence.add_argument("--revision", required=True)
    evidence.add_argument("--inputs-sha256", required=True)
    generate = commands.add_parser("scaffold")
    generate.add_argument("profile", type=Path)
    generate.add_argument("id")
    generate.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        if args.action == "validate":
            for path in args.profiles:
                validate(json.loads(path.read_text(encoding="utf-8")))
        elif args.action == "evidence":
            validate_evidence(args.profile, json.loads(args.report.read_text(encoding="utf-8")),
                              args.report.parent, args.revision, args.inputs_sha256)
        else:
            scaffold(args.profile, args.id, args.output)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"Platform profile: {error}\n")


if __name__ == "__main__":
    main()
