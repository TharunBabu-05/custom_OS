"""Validate and display a version-1 OurOS support export without the guest."""

import argparse
import json
from pathlib import Path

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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    args = parser.parse_args()
    try:
        result = read_bundle(args.bundle)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    for section in FIELDS:
        print(section)
        for key, value in result[section].items():
            print(f"  {key} = {value}")
