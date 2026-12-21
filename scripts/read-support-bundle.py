"""Validate a guest support export or project allowlisted records from a UART capture."""

import argparse
import json
from pathlib import Path
import re
import runpy

FIELDS = {
    "devices": {"claims", "block_cache_pages", "block_read_misses", "managed_pages"},
    "services": {"configured", "active", "failed", "scheduled", "restricted"},
    "trace": {"syscalls", "interrupts", "switches", "faults", "receives", "kernel_switches"},
}


def unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("Duplicate support field")
    return fields


def read_bundle(path):
    with path.open("rb") as stream:
        raw = stream.read(1025)
    if len(raw)>1024:
        raise ValueError("Support bundle exceeds 1024 bytes")
    result = json.loads(raw.decode("ascii"), object_pairs_hook=unique_fields)
    if (not isinstance(result, dict) or result.keys() != FIELDS.keys() | {"format", "version"}
            or result["format"] != "ouros-support" or type(result["version"]) is not int
            or result["version"] != 1):
        raise ValueError("Unsupported support bundle format")
    for section, keys in FIELDS.items():
        values = result[section]
        if (not isinstance(values, dict) or values.keys() != keys
                or any(type(value) is not int or not 0 <= value < 2**64 for value in values.values())):
            raise ValueError(f"Invalid {section} counters")
    return result


BOOT_STAGES = frozenset(("console", "page-allocator", "early-mmu", "heap", "ramfs", "device-setup",
                         "monitor-ready", "boot-mount", "data-mount", "startup-mmu", "timer", "shell-launch"))


def project(profile, lines, counters=None):
    checks = {}
    stages = {}
    devices = set()
    crashes = set()
    build = firmware = medium = memory = clock_hz = None
    for line in lines:
        if match := re.fullmatch(r"Build commit=([0-9a-f]{7,40})(-dirty)?", line):
            if build is not None:
                raise ValueError("Support export requires a single boot capture")
            build = {"revision": match[1], "dirty": bool(match[2])}
        if match := re.fullmatch(r"PLATFORM_BOOT_V1 profile=(\S+) firmware=(\S+) console=\S+ media=(\S+) .+", line):
            identity = "qemu_virt" if profile["id"] == "aarch64-qemu-virt" else profile["id"]
            if firmware is not None or match[1] != identity or match[2] not in profile["firmware"]:
                raise ValueError("Support capture differs from the selected board profile")
            firmware = match[2]
            medium = match[3] if match[3] in profile["boot_media"] else None
        if match := re.fullmatch(r"PLATFORM_BOOT_MEDIA_V1 driver=(\S+) partition=\d+", line):
            if match[1] in profile["boot_media"]:
                medium = match[1]
        if match := re.fullmatch(r"PLATFORM_CHECK_V1 ([a-z-]+)=(PASS|FAIL|SKIP|REQUESTED)", line):
            if match[1] in profile["required_checks"]:
                checks[match[1]] = match[2]
        if match := re.fullmatch(r"PLATFORM_MEMORY_V1 managed_bytes=(0x[0-9a-f]{1,16}) allocated_bytes=(0x[0-9a-f]{1,16})", line):
            managed, allocated = (int(value, 16) for value in match.groups())
            if 0 <= allocated <= managed:
                memory = {"managed_bytes": managed, "allocated_bytes": allocated}
        if match := re.fullmatch(r"Boot timing origin=kernel_entry counter_hz=(\d{1,12})", line):
            clock_hz = int(match[1])
        if match := re.fullmatch(r"Boot stage ([a-z-]+) elapsed_ticks=(\d{1,20}) delta_ticks=(\d{1,20}) status=(ok|failed)", line):
            if match[1] in BOOT_STAGES and int(match[3]) <= int(match[2]) < 2**64:
                stages[match[1]] = {"elapsed_ticks": int(match[2]), "delta_ticks": int(match[3]), "state": match[4]}
        if match := re.fullmatch(r"PLATFORM_DEVICE_V1 bus=([a-z0-9-]+) address=0x[0-9a-f]+ vendor=(0x[0-9a-f]{1,16}) "
                                 r"device=(0x[0-9a-f]{1,16}) driver=([a-z0-9-]+)", line):
            observed = (match[1], int(match[2], 16), int(match[3], 16), match[4])
            if any(observed == (d["bus"], d["vendor"], d["device"], d["driver"]) for d in profile["devices"]):
                devices.add(observed)
        if match := re.fullmatch(r"Crash summary v1 component=.+ pid=\d+ pc=0x[0-9a-f]{1,16} esr=(0x[0-9a-f]{1,16})", line):
            if profile["architecture"] == "aarch64":
                crashes.add(("aarch64-exception-class", (int(match[1], 16) >> 26) & 63))
    if not build or not firmware:
        raise ValueError("Support capture lacks a build stamp or platform report")
    return {"format": "ouros-support", "version": 2, "profile": profile["id"],
            "architecture": profile["architecture"], "build": build, "firmware": firmware,
            "boot_medium": medium, "memory": memory, "checks": checks,
            "boot_timeline": {"counter_hz": clock_hz, "stages": stages, "check_order": list(checks)},
            "devices": [{"bus": b, "vendor": v, "device": d, "driver": name} for b, v, d, name in sorted(devices)],
            "crash_identifiers": [{"kind": kind, "value": value} for kind, value in sorted(crashes)],
            "counters": {key: counters[key] for key in FIELDS} if counters else None}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("--uart", type=Path, help="Project an allowlisted support bundle from a capture")
    parser.add_argument("--profile", type=Path)
    parser.add_argument("--counters", type=Path, help="Optional guest v1 support export")
    args = parser.parse_args()
    try:
        if args.uart:
            if not args.profile:
                parser.error("--uart requires --profile")
            validator = runpy.run_path(str(Path(__file__).with_name("platform-profile.py")))["validate"]
            profile = validator(json.loads(args.profile.read_text(encoding="utf-8")))
            with args.uart.open("rb") as stream:
                raw = stream.read(4 * 1024 * 1024 + 1)
            if len(raw) > 4 * 1024 * 1024:
                raise ValueError("UART input exceeds 4 MiB")
            lines = raw.decode("utf-8", errors="replace").splitlines()
            result = project(profile, lines, read_bundle(args.counters) if args.counters else None)
            with args.bundle.open("x", encoding="utf-8") as stream:
                json.dump(result, stream, indent=2)
                stream.write("\n")
            print(f"Support bundle: {args.bundle}")
            parser.exit()
        result = read_bundle(args.bundle)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"{error}\n")
    for section in FIELDS:
        print(section)
        for key, value in result[section].items():
            print(f"  {key} = {value}")
