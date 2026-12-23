"""Reject commits that are too large or mix too many subsystems.

A subsystem is the first two path components under arch/, drivers/, kernel/
and user/ (for example kernel/process or drivers/storage), and the first
component elsewhere (filesystem, network, lib, boards, ...). Tests, docs,
proof captures, headers and the build and test scripts travel with the code
they belong to and do not count as subsystems; their lines do count toward the
size limit except for docs and proofs. A C file whose tokens did not change
(layout only, as from scripts/format-code.py --fix) counts as neither.

A commit that must break the rule states why in a trailer line:

    Scope-Exception: <reason>

Every non-merge commit subject also follows Conventional Commits:
type(scope): summary, at most 72 characters, with no trailing period.
"""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import sys

MAX_SUBSYSTEMS = 3
MAX_CODE_LINES = 1500
NEUTRAL = ("tests/", "docs/", "proofs/", "include/", ".github/", "scripts/")
UNCOUNTED_LINES = ("docs/", "proofs/", "README.md", "PROVENANCE.md")
TWO_LEVEL = ("arch", "drivers", "kernel", "user")
EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
C_TOKENS = runpy.run_path(str(Path(__file__).with_name("proof-index.py")))["c_tokens"]


def git(root, *args):
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, check=True).stdout


def blobs(root, specs):
    """Contents of each 'revision:path' in specs, or None where it does not exist."""
    if not specs:
        return []
    out = subprocess.run(["git", "-C", str(root), "cat-file", "--batch"], input="".join(f"{s}\n" for s in specs).encode(),
                         capture_output=True, check=True).stdout
    result, at = [], 0
    for _ in specs:
        end = out.index(b"\n", at)
        header, at = out[at:end].split(), end + 1
        if len(header) == 3 and header[1] == b"blob":
            size = int(header[2])
            result.append(out[at:at + size])
            at += size + 1
        else:
            result.append(None)
    return result


def layout_only(root, base, commit, paths):
    """The C files in paths whose tokens are the same in base and commit."""
    sources = [path for path in paths if path.endswith((".c", ".h"))]
    old = blobs(root, [f"{base}:{path}" for path in sources])
    new = blobs(root, [f"{commit}:{path}" for path in sources])
    return {path for path, a, b in zip(sources, old, new) if a is not None and b is not None and C_TOKENS(a) == C_TOKENS(b)}


def subsystem(path):
    if path.startswith(NEUTRAL) or "/" not in path:
        return None
    parts = path.split("/")
    return "/".join(parts[:2]) if parts[0] in TWO_LEVEL and len(parts) > 2 else parts[0]


def check_commit(root, commit):
    message = git(root, "log", "-1", "--format=%B", commit)
    exception = [line for line in message.splitlines() if line.startswith("Scope-Exception:") and line[16:].strip()]
    parents = git(root, "rev-list", "--parents", "-n", "1", commit).split()
    if len(parents) > 2:
        return None  # merge commits are not authored changes
    base = parents[1] if len(parents) == 2 else EMPTY_TREE
    systems, lines = set(), 0
    rows = [row.split("\t", 2) for row in git(root, "diff", "--numstat", "--no-renames", base, commit).splitlines()]
    layout = layout_only(root, base, commit, [path for added, _, path in rows if added != "-"])
    for added, deleted, path in rows:
        if path in layout:
            continue
        if (name := subsystem(path)):
            systems.add(name)
        if added != "-" and not path.startswith(UNCOUNTED_LINES):
            lines += int(added) + int(deleted)
    problems = []
    if len(systems) > MAX_SUBSYSTEMS:
        problems.append(f"{len(systems)} subsystems ({', '.join(sorted(systems))}); limit {MAX_SUBSYSTEMS}")
    if lines > MAX_CODE_LINES:
        problems.append(f"{lines} changed code lines; limit {MAX_CODE_LINES}")
    if not problems or exception:
        return None
    subject = message.splitlines()[0] if message else ""
    return f"{commit[:12]} {subject}: " + "; ".join(problems)


def commits_in(root, revision_range):
    if ".." not in revision_range:
        return [git(root, "rev-parse", revision_range).strip()]
    start, end = revision_range.split("..", 1)
    if not start.strip("0") or subprocess.run(["git", "-C", str(root), "cat-file", "-e", start + "^{commit}"],
                                              capture_output=True).returncode:
        # New branch or rewritten history: check only the tip commit.
        return [git(root, "rev-parse", end).strip()]
    return git(root, "rev-list", "--reverse", revision_range).split()


def check(root, revision_range):
    return [problem for commit in commits_in(root, revision_range) if (problem := check_commit(root, commit))]


SUBJECT = re.compile(r"(feat|fix|docs|test|chore|refactor|perf|ci|build|style|revert)(\([a-z0-9][a-z0-9,./_-]*\))?!?: \S")
MAX_SUBJECT = 72


def subject_problem(subject):
    """Why a commit subject breaks the Conventional Commits rule, or None."""
    if not SUBJECT.match(subject):
        return "subject must start with type(scope): such as fix(net): or docs:"
    if len(subject) > MAX_SUBJECT:
        return f"subject is {len(subject)} characters; limit {MAX_SUBJECT}"
    if subject.endswith("."):
        return "subject must not end with a period"
    return None


def check_subjects(root, revision_range):
    problems = []
    for commit in commits_in(root, revision_range):
        if len(git(root, "rev-list", "--parents", "-n", "1", commit).split()) > 2:
            continue  # merge commits keep git's generated subject
        subject = git(root, "log", "-1", "--format=%s", commit).strip()
        if (problem := subject_problem(subject)):
            problems.append(f"{commit[:12]} {subject}: {problem}")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("range", nargs="?", default="HEAD", help="A commit or A..B range (default HEAD)")
    args = parser.parse_args()
    problems = check(".", args.range)
    subjects = check_subjects(".", args.range)
    if problems:
        print("Commits that exceed the scope policy (split them, or add a Scope-Exception: trailer with the reason):")
        for problem in problems:
            print("  " + problem)
    if subjects:
        print("Commit subjects that break the message rule (see docs/CONTRIBUTING.md):")
        for problem in subjects:
            print("  " + problem)
    if problems or subjects:
        sys.exit(1)
    print(f"PASS: commits in {args.range} stay within {MAX_SUBSYSTEMS} subsystems and {MAX_CODE_LINES} code lines, "
          f"with type(scope): subjects of at most {MAX_SUBJECT} characters.")


if __name__ == "__main__":
    main()
