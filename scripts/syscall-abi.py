"""Check or regenerate the frozen public syscall numbers, errors and policy constants."""

import argparse
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
V1_RESOLVED_COLLISIONS = {"UOS_ESTOPPED": (-28, -30)}


def load_table(path, expected_version=None, unique_errors=False):
    """Parse an ABI table TSV and validate entry uniqueness and syscall numbering."""
    lines = [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()
             if line and not line.startswith("#")]
    if not lines or len(lines[0]) != 2 or lines[0][0] != "version":
        raise ValueError(f"Expected version header in {path.name}")
    version = lines.pop(0)[1]
    if expected_version is not None and version != expected_version:
        raise ValueError(f"Expected ABI version {expected_version} in {path.name}, got {version}")
    kinds = {"syscall": [], "permission": [], "filter": [], "error": []}
    seen = set()
    seen_errors = {}
    for row in lines:
        if len(row) != 3:
            raise ValueError(f"Malformed ABI row in {path.name}: {row}")
        kind, name, raw_number = row
        if kind not in kinds or name in seen or not re.fullmatch(r"UOS_[A-Z0-9_]+", name):
            raise ValueError(f"Invalid ABI entry {kind} {name}")
        number = int(raw_number)
        if kind == "error":
            if number >= 0:
                raise ValueError(f"ABI error {name} must be negative: {number}")
            if unique_errors and number in seen_errors:
                raise ValueError(f"Duplicate ABI error value {number} for {name} and {seen_errors[number]}")
            seen_errors[number] = name
        kinds[kind].append((name, number))
        seen.add(name)
    if [number for _, number in kinds["syscall"]] != list(range(143)):
        raise ValueError(f"ABI v{version} requires syscall IDs 0 through 142")
    return kinds


def check_v1_compatibility(v1, v1_1):
    """Ensure ABI v1.1 preserves all non-colliding v1 symbols and values."""
    for kind in ("syscall", "permission", "filter"):
        v1_map = dict(v1[kind])
        v1_1_map = dict(v1_1[kind])
        for name, value in v1_map.items():
            if v1_1_map.get(name) != value:
                raise ValueError(f"ABI v1 compatibility break in {kind} {name}")
    v1_1_errors = dict(v1_1["error"])
    for name, value in v1["error"]:
        expected = V1_RESOLVED_COLLISIONS[name][1] if name in V1_RESOLVED_COLLISIONS else value
        if name in V1_RESOLVED_COLLISIONS and value != V1_RESOLVED_COLLISIONS[name][0]:
            raise ValueError(f"Unexpected v1 collision baseline for {name}: {value}")
        if v1_1_errors.get(name) != expected:
            raise ValueError(f"ABI v1 compatibility break in error {name}: expected {expected}")


def enum(tag, rows, extra=()):
    """Lay the enum out as clang-format does (.clang-format: ColumnLimit 120, AllowShortEnums),
    so the generated blocks pass both this check and scripts/format-code.py."""
    members = [f"{name} = {value}" for name, value in rows] + list(extra)
    line = f"enum{tag} {{ " + ", ".join(members) + " };"
    if len(line) <= 120:
        return line
    return f"enum{tag} {{\n" + ",\n".join("    " + member for member in members) + "\n};"


def render_blocks(constants):
    """Build generated C header blocks for the parsed ABI table."""
    calls = constants["syscall"]
    return {
        "syscalls": enum(" uos_syscall", calls) + f"\n#define UOS_SYS_LAST {calls[-1][0]}",
        "permissions": enum(" uos_permission", constants["permission"], [
            "UOS_POLICY_ALL = " + " | ".join(name for name, _ in constants["permission"]),
        ]),
        "filters": enum("", constants["filter"]),
        "errors": "\n".join(f"#define {name} ({value}LL)" for name, value in constants["error"]),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--update", action="store_true")
    options = parser.parse_args()
    v1 = load_table(ROOT / "docs/syscall-abi-v1.tsv", expected_version="1", unique_errors=False)
    v1_1 = load_table(ROOT / "docs/syscall-abi-v1.1.tsv", expected_version="1.1", unique_errors=True)
    check_v1_compatibility(v1, v1_1)
    blocks = render_blocks(v1_1)
    header = ROOT / "include/user_abi.h"
    original = header.read_text(encoding="utf-8")
    generated = original
    for key, body in blocks.items():
        begin = f"/* abi-v1:{key}:begin */"
        end = f"/* abi-v1:{key}:end */"
        pattern = re.escape(begin) + r".*?" + re.escape(end)
        generated, count = re.subn(pattern, lambda _: f"{begin}\n{body}\n{end}", generated, flags=re.S)
        if count != 1:
            raise ValueError(f"Expected one generated {key} block")
    if original != generated:
        if not options.update:
            raise ValueError("include/user_abi.h differs from docs/syscall-abi-v1.1.tsv")
        header.write_text(generated, encoding="utf-8", newline="\n")
    print("PASS: ABI v1.1 header matches syscall-abi-v1.1.tsv (v1 compatible, unique errors).")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"Syscall ABI check: {error}")
