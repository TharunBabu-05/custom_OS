"""Check or regenerate the frozen public syscall numbers, errors and policy constants."""

import argparse
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]


def load_table(path):
    lines = [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()
             if line and not line.startswith("#")]
    if not lines or lines.pop(0) != ["version", "1"]:
        raise ValueError("Expected the version 1 ABI table")
    kinds = {"syscall": [], "permission": [], "filter": [], "error": []}
    seen = set()
    for kind, name, number in lines:
        if kind not in kinds or name in seen or not re.fullmatch(r"UOS_[A-Z0-9_]+", name):
            raise ValueError(f"Invalid ABI entry {kind} {name}")
        kinds[kind].append((name, int(number)))
        seen.add(name)
    if [number for _, number in kinds["syscall"]] != list(range(142)):
        raise ValueError("ABI v1 requires syscall IDs 0 through 141")
    return kinds


def enum(tag, rows, extra=()):
    members = [f"    {name}={value}" for name, value in rows] + list(extra)
    return f"enum{tag} {{\n" + ",\n".join(members) + "\n};"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--update", action="store_true")
    options = parser.parse_args()
    constants = load_table(ROOT / "docs/syscall-abi-v1.tsv")
    calls = constants["syscall"]
    blocks = {
        "syscalls": enum(" uos_syscall", calls) + f"\n#define UOS_SYS_LAST {calls[-1][0]}",
        "permissions": enum(" uos_permission", constants["permission"], [
            "    UOS_POLICY_ALL=" + "|".join(name for name, _ in constants["permission"]),
        ]),
        "filters": enum("", constants["filter"]),
        "errors": "\n".join(f"#define {name} ({value}LL)" for name, value in constants["error"]),
    }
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
            raise ValueError("include/user_abi.h differs from the ABI v1 table")
        header.write_text(generated, encoding="utf-8", newline="\n")
    print("PASS: ABI v1 header matches the frozen syscall, error and policy table.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"Syscall ABI check: {error}")
