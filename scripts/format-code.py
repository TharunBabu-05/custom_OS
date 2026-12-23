"""Check or apply the repository C style (.clang-format) with a pinned clang-format.

Formats every tracked .c and .h file except:
  - paths frozen in docs/hardware-freeze.json (they change only with a Pi capture);
  - third-party sources listed in THIRD_PARTY.
The clang-format version is pinned so local and CI output match exactly.
Install it with
    python -m pip install --only-binary=:all: --require-hashes --target build/clang-format -r scripts/ci-format-requirements.txt
or set OUROS_CLANG_FORMAT to a clang-format binary of that version. The
MSYS2 Clang64 build in .dist/ is also found automatically.
"""

import argparse
import fnmatch
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
REQUIRED_VERSION = "23.1.5"
THIRD_PARTY = ["tests/fixtures/yxml/*"]
BATCH = 64


def find_clang_format():
    candidates = [os.environ.get("OUROS_CLANG_FORMAT"),
                  str(ROOT / "build/clang-format/clang_format/data/bin/clang-format.exe"),
                  str(ROOT / "build/clang-format/clang_format/data/bin/clang-format"),
                  str(ROOT / ".dist/msys-clang/clang64/bin/clang-format.exe"),
                  shutil.which("clang-format")]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            version = subprocess.run([candidate, "--version"], capture_output=True, text=True).stdout
            if f"version {REQUIRED_VERSION}" in version:
                return candidate
    raise SystemExit(f"clang-format {REQUIRED_VERSION} not found; run: python -m pip install --only-binary=:all: "
                     "--require-hashes --target build/clang-format -r scripts/ci-format-requirements.txt")


def excluded_patterns(root):
    patterns = list(THIRD_PARTY)
    freeze = root / "docs/hardware-freeze.json"
    if freeze.exists():
        for spec in json.loads(freeze.read_text(encoding="utf-8"))["paths"]:
            patterns.append(spec if any(ch in spec for ch in "*?[") or spec.endswith((".c", ".h")) else spec + "/*")
    return patterns


def tracked_sources(root):
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "*.c", "*.h"],
                            capture_output=True, check=True).stdout.decode("utf-8").split("\0")
    patterns = excluded_patterns(root)
    return [path for path in listed if path and not any(fnmatch.fnmatchcase(path, p) for p in patterns)]


def run(tool, files, fix):
    unformatted = []
    for start in range(0, len(files), BATCH):
        batch = files[start:start+BATCH]
        if fix:
            subprocess.run([tool, "-i", "--style=file", *batch], cwd=ROOT, check=True)
            continue
        result = subprocess.run([tool, "--dry-run", "--style=file", *batch], cwd=ROOT, capture_output=True, text=True)
        for line in result.stderr.splitlines():
            # "path:line:col: warning: code should be clang-formatted"
            if "code should be clang-formatted" in line:
                unformatted.append(line.split(":", 1)[0].replace("\\", "/"))
    return sorted(set(unformatted))


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--fix", action="store_true", help="Rewrite files in place")
    parser.add_argument("files", nargs="*", help="Limit to these paths (default: every covered file)")
    args = parser.parse_args()
    tool = find_clang_format()
    covered = tracked_sources(ROOT)
    files = covered if not args.files else [f.replace("\\", "/") for f in args.files if f.replace("\\", "/") in set(covered)]
    result = run(tool, files, args.fix)
    if args.fix:
        print(f"Formatted {len(files)} files with clang-format {REQUIRED_VERSION}.")
        return
    if result:
        print("Files that do not match .clang-format (run python scripts/format-code.py --fix):")
        for path in result:
            print("  " + path)
        sys.exit(1)
    print(f"PASS: {len(files)} C sources match .clang-format (clang-format {REQUIRED_VERSION}).")


if __name__ == "__main__":
    main()
