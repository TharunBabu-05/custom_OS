"""Fail when a frozen hardware-only path changes without an approval.

docs/hardware-freeze.json lists paths that only physical hardware can verify.
Every commit after "since" that touches one of them must appear in "approved"
with a reason (for example, the commit that came with a fresh Pi capture).
Uncommitted changes to frozen paths are reported too, so the check also works
before a commit. Delete the file, or empty "paths", to lift the freeze.
"""

import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args], text=True, encoding="utf-8",
                                   stderr=subprocess.PIPE)


def load(root):
    path = root / "docs/hardware-freeze.json"
    if not path.exists():
        return None
    freeze = json.loads(path.read_text(encoding="utf-8"))
    if set(freeze) != {"reason", "since", "paths", "approved"}:
        raise ValueError("hardware-freeze.json: expected reason, since, paths and approved")
    if not isinstance(freeze["reason"], str) or not freeze["reason"].strip():
        raise ValueError("hardware-freeze.json: reason must be text")
    if not isinstance(freeze["paths"], list) or not all(isinstance(p, str) and p for p in freeze["paths"]):
        raise ValueError("hardware-freeze.json: paths must be a list of path specs")
    for entry in freeze["approved"]:
        if (not isinstance(entry, dict) or set(entry) != {"commit", "reason"} or
                not isinstance(entry["commit"], str) or len(entry["commit"]) < 7 or
                not isinstance(entry["reason"], str) or not entry["reason"].strip()):
            raise ValueError("hardware-freeze.json: each approval needs a commit (7+ hex digits) and a reason")
    return freeze


def check(root, include_worktree=True):
    freeze = load(root)
    if not freeze or not freeze["paths"]:
        return []
    paths = freeze["paths"]
    for spec in paths:
        if not git(root, "ls-files", "--", spec).strip():
            raise ValueError(f"hardware-freeze.json: {spec} matches no tracked file")
    try:
        git(root, "rev-parse", "--verify", freeze["since"] + "^{commit}")
    except subprocess.CalledProcessError:
        raise ValueError(f"hardware-freeze.json: commit {freeze['since']} is not in this history "
                         "(a shallow clone needs fetch-depth: 0)") from None
    approved = [entry["commit"] for entry in freeze["approved"]]
    problems = []
    for commit in git(root, "rev-list", f"{freeze['since']}..HEAD", "--", *paths).split():
        if any(commit.startswith(prefix) for prefix in approved):
            continue
        files = git(root, "diff-tree", "--no-commit-id", "--name-only", "-r", commit, "--", *paths).split()
        subject = git(root, "log", "-1", "--format=%s", commit).strip()
        problems.append(f"{commit[:12]} {subject}: {', '.join(files)}")
    if include_worktree:
        changed = set(git(root, "diff", "--name-only", "HEAD", "--", *paths).split())
        if changed:
            problems.append("uncommitted: " + ", ".join(sorted(changed)))
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--committed-only", action="store_true", help="Ignore uncommitted changes")
    args = parser.parse_args()
    problems = check(ROOT, include_worktree=not args.committed_only)
    if problems:
        print("Frozen hardware-only paths changed without approval (see docs/hardware-freeze.json):")
        for problem in problems:
            print("  " + problem)
        sys.exit(1)
    print("PASS: no unapproved changes to frozen hardware-only paths.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Hardware freeze: {error}")
