"""Validate the archived Pi transcripts and render the proof and feature tables."""

import argparse
from collections import Counter
from datetime import date
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import quote


ROOT = Path(__file__).resolve().parents[1]
CAPTURE_FIELDS = {"date", "board", "commit", "scope", "pass", "fail", "sha256", "anomalies"}
BOARD_NAMES = {
    "rpi5-header": "Pi 5 (header UART)",
    "rpi5": "Pi 5 (debug UART)",
    "rpi_zero2w": "Pi Zero 2 W",
    "pi5": "Pi 5 (UART profile unrecorded)",
}
LEVELS = {
    "works": "The stated scope has a passing physical or emulated result.",
    "partial": "Part of the feature works and the row names the remaining gap.",
    "probe-only": "Evidence covers discovery, preflight, or diagnostics.",
    "unproven": "The requested end-to-end result lacks a passing record.",
}
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
ISSUE = re.compile(
    r"^(?P<issue>FAIL:|FATAL\b|PANIC\b|Kernel panic\b|CPU halted\b|Serial receive error\b|"
    r"Unknown command\.|App load failed:|shell: (?:unknown command|input rejected)|"
    r"child exit=[1-9]\d*\b|Data check (?:failed|unavailable)\b)",
    re.IGNORECASE,
)
BUILD_COMMIT = re.compile(r"^Build commit=([0-9a-f]{7,40}(?:-dirty)?)$")


def unique_fields(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"Duplicate field {key!r}")
        result[key] = value
    return result


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique_fields)


def observe(path):
    raw = path.read_bytes()
    lines = [ANSI.sub("", line).strip() for line in raw.decode("utf-8-sig").splitlines()]
    issues = Counter()
    for line in lines:
        match = ISSUE.match(line)
        if match:
            issues[match["issue"]] += 1
    return {
        # Git stores the transcripts with LF endings.
        "sha256": hashlib.sha256(raw.replace(b"\r\n", b"\n")).hexdigest(),
        "pass": sum(bool(re.match(r"^PASS:\s+\S", line)) for line in lines),
        "fail": sum(n for label, n in issues.items() if label.lower() in ("fail:", "fatal", "panic", "kernel panic")),
        "issues": issues,
        "boards": {match[1] for line in lines if (match := re.match(r"^Board=(\S+)", line))},
        "commits": {match[1] for line in lines if (match := BUILD_COMMIT.match(line))},
    }


def text_field(value):
    return isinstance(value, str) and bool(value.strip()) and not any(c in value for c in "\r\n")


def cell(value):
    return str(value).replace("|", "&#124;").replace("<", "&lt;").replace(">", "&gt;")


def load_captures(root):
    directory = root / "proofs"
    captures = {p.relative_to(directory).as_posix(): p for p in directory.rglob("*.txt") if p.is_file()}
    registry = read_json(directory / "captures.json")
    missing = captures.keys() - registry.keys()
    stale = registry.keys() - captures.keys()
    if missing or stale:
        raise ValueError(f"Unclassified captures: {', '.join(sorted(missing)) or 'none'}. "
                         f"Missing capture files: {', '.join(sorted(stale)) or 'none'}.")
    if not registry:
        raise ValueError("The proof archive is empty")
    records = []
    for name, record in registry.items():
        if set(record) != CAPTURE_FIELDS:
            raise ValueError(f"{name}: invalid capture fields")
        if date.fromisoformat(record["date"]).isoformat() != record["date"] or not name.endswith(record["date"] + ".txt"):
            raise ValueError(f"{name}: invalid capture date")
        if record["board"] not in BOARD_NAMES or not text_field(record["scope"]):
            raise ValueError(f"{name}: invalid board or scope")
        if record["commit"] is not None and not re.fullmatch(r"[0-9a-f]{7,40}(?:-dirty)?", record["commit"]):
            raise ValueError(f"{name}: invalid commit")
        if not isinstance(record["anomalies"], list) or not all(map(text_field, record["anomalies"])):
            raise ValueError(f"{name}: invalid anomalies")
        observed = observe(captures[name])
        if observed["boards"] and observed["boards"] != {record["board"]}:
            raise ValueError(f"{name}: board metadata disagrees with the transcript")
        for field in ("pass", "fail", "sha256"):
            if type(record[field]) is not type(observed[field]) or record[field] != observed[field]:
                raise ValueError(f"{name}: {field} changed. Review the capture and update its metadata.")
        if observed["commits"] and record["commit"] is not None and record["commit"] not in observed["commits"]:
            raise ValueError(f"{name}: commit metadata disagrees with the transcript")
        records.append((name, record, observed["issues"], observed["commits"]))
    records.sort(key=lambda entry: entry[0])
    records.sort(key=lambda entry: entry[1]["date"], reverse=True)
    return records


def capture_table(records):
    rows = [
        "## Capture verification matrix",
        "",
        f"**{len(records)} captures classified.** PASS counts printed assertions. FAIL counts explicit "
        "FAIL and fatal or panic lines. Other diagnostics and known limitations appear in the last "
        "column. A zero count only means the transcript has no matching lines. "
        "Commit is the metadata value or the `Build commit=` line printed by the kernel; "
        "`Multiple` means the capture spans more than one build and the hashes appear in the last "
        "column; `Unrecorded` means neither source has it. "
        "[Capture metadata and SHA-256 hashes](captures.json)",
        "",
        "| Capture | Date | Board | Commit | Scope | PASS | FAIL | Known anomalies and diagnostics |",
        "| --- | --- | --- | --- | --- | ---: | ---: | --- |",
    ]
    for name, record, issues, commits in records:
        notes = record["anomalies"] + [", ".join(f"`{label}` x{n}" for label, n in issues.items())]
        if len(commits) > 1:
            notes.append("Build commits: " + ", ".join(f"`{commit}`" for commit in sorted(commits)))
        if record["commit"]:
            commit = f"`{record['commit']}`"
        elif len(commits) == 1:
            commit = f"`{next(iter(commits))}`"
        elif len(commits) > 1:
            commit = "Multiple"
        else:
            commit = "Unrecorded"
        rows.append(f"| [{name}]({quote(name)}) | {record['date']} | {BOARD_NAMES[record['board']]} | "
                    f"{commit} | {cell(record['scope'])} | {record['pass']} | {record['fail']} | "
                    f"{cell(' '.join(note for note in notes if note) or 'None recorded')} |")
    return rows


def hardware_check(row):
    """Describe the newest physical capture for one feature, from proof-coverage.json."""
    status = row.get("status") if row else None
    if status is None:
        return "Not tracked"
    if status == "no-physical-capture":
        return "None (QEMU or host only)"
    date, revision, changed = row.get("capture_date"), row.get("capture_commit"), row.get("changed_files")
    if revision:
        dirty = revision.endswith("-dirty")
        revision = f"`{revision.removesuffix('-dirty')[:7]}{'-dirty' if dirty else ''}`"
    files = f"{changed} covered file{'' if changed == 1 else 's'} changed since"
    if status == "current":
        return f"{revision} {date}; no covered file changed since"
    if status == "stale":
        return f"{revision} {date}; **{files}**"
    if status == "dirty-capture":
        return f"{revision} {date} (uncommitted build); **{files}**"
    if status == "unrecorded-commit":
        return f"{date}; build commit not recorded"
    if status == "commit-unavailable":
        return f"{revision} {date}; commit not in this history"
    raise ValueError(f"unknown proof coverage status {status!r}")


RECHECK = {"stale", "dirty-capture", "unrecorded-commit", "commit-unavailable"}


def needs_recheck(row):
    """True when a physical result exists but today's code is not shown to be the code that ran."""
    return bool(row) and row.get("status") in RECHECK


TABLE_PATH = "docs/feature-status.md"


def feature_summary(root):
    """A short count of maturity levels for README.md; the full table lives in docs/feature-status.md."""
    entries = read_json(root / "docs/feature-status.yml")
    coverage_path = root / "docs/proof-coverage.json"
    hardware = read_json(coverage_path)["features"] if coverage_path.exists() else {}
    rows = []
    for level in LEVELS:
        chosen = [entry for entry in entries if entry["maturity"] == level]
        if not chosen:
            continue
        line = f"- **{level}**: {len(chosen)} feature{'' if len(chosen) == 1 else 's'}"
        recheck = sum(needs_recheck(hardware.get(entry["feature"])) for entry in chosen) if level == "works" else 0
        if recheck:
            line += f", {recheck} of them marked *needs re-check* until the next hardware capture"
        rows.append(line + ".")
    rows += ["", f"[Full feature table with scope, evidence and hardware freshness]({TABLE_PATH})"]
    return rows


def feature_table(root, records, prefix="../"):
    """The full feature table. Links are relative to TABLE_PATH, so they carry prefix."""
    source = root / "docs/feature-status.yml"
    # This file uses the JSON subset of YAML so the check needs only Python.
    entries = read_json(source)
    names = set()
    capture_names = {entry[0] for entry in records}
    # Read the committed coverage file, not live Git history, so the table is
    # identical in shallow clones. verify() refreshes that file first.
    coverage_path = root / "docs/proof-coverage.json"
    hardware = read_json(coverage_path)["features"] if coverage_path.exists() else {}
    rows = [
        "Maturity describes the scope in each row. A QEMU result covers the emulator setup shown. "
        "Hardware check gives the build commit of the newest physical capture and how many files that "
        "feature depends on have changed since; a changed count means today's code has not been run on hardware. "
        "A C file whose only changes are layout (formatting, with the same C tokens) is not counted. "
        f"[Status source]({prefix}docs/feature-status.yml) · "
        f"[Pi 5 capture matrix]({prefix}proofs/README.md#capture-verification-matrix)",
        "",
    ]
    rows += [f"- **{level}**. {description}" for level, description in LEVELS.items()]
    rows += ["- **works** (needs re-check). The result held on hardware, but covered files changed since, or the "
             "capture's build commit is uncommitted, unrecorded or missing. It is expected to hold until a new "
             "capture confirms it."]
    rows += ["", "| Feature | Maturity | Verified scope or current gap | Evidence | Hardware check |",
             "| --- | --- | --- | --- | --- |"]
    for entry in entries:
        if set(entry) != {"feature", "maturity", "scope", "proofs"}:
            raise ValueError(f"{source.name}: invalid feature fields")
        feature, level, scope = (entry[key] for key in ("feature", "maturity", "scope"))
        if not text_field(feature) or feature.casefold() in names or level not in LEVELS or not text_field(scope):
            raise ValueError(f"{source.name}: invalid or duplicate feature {feature!r}")
        names.add(feature.casefold())
        refs = entry["proofs"]
        if not isinstance(refs, list) or not refs:
            raise ValueError(f"{feature}: missing evidence links")
        links = []
        for ref in refs:
            if set(ref) != {"label", "path"} or not text_field(ref["label"]) or not text_field(ref["path"]):
                raise ValueError(f"{feature}: invalid evidence link")
            path, _, anchor = ref["path"].partition("#")
            target = (root / path).resolve()
            if not target.is_relative_to(root) or not target.is_file():
                raise ValueError(f"{feature}: missing repository evidence {path}")
            proofs = root / "proofs"
            if target.is_relative_to(proofs) and target.suffix == ".txt":
                if target.relative_to(proofs).as_posix() not in capture_names:
                    raise ValueError(f"{feature}: evidence is outside the capture catalog")
            if anchor:
                headings = re.findall(r"^#+\s+(.+)$", target.read_text(encoding="utf-8"), re.MULTILINE)
                if anchor not in {re.sub(r"[^\w -]", "", heading.lower()).replace(" ", "-") for heading in headings}:
                    raise ValueError(f"{feature}: missing evidence heading {ref['path']}")
            links.append(f"[{cell(ref['label'])}]({prefix}{quote(ref['path'], safe='/#')})")
        maturity = f"**{level}**"
        if level == "works" and needs_recheck(hardware.get(feature)):
            maturity += " (needs re-check)"
        rows.append(f"| {cell(feature)} | {maturity} | {cell(scope)} | {' · '.join(links)} | "
                    f"{hardware_check(hardware.get(feature))} |")
    if not names:
        raise ValueError(f"{source.name}: expected at least one feature row")
    return rows


def generated(path, marker, rows):
    content = path.read_text(encoding="utf-8")
    begin, end = f"<!-- {marker}:begin -->", f"<!-- {marker}:end -->"
    if content.count(begin) != 1 or content.count(end) != 1 or content.index(begin) >= content.index(end):
        raise ValueError(f"{path.name}: expected exactly one ordered pair of {marker} markers")
    first = content.index(begin)
    last = content.index(end) + len(end)
    return content, content[:first] + "\n".join([begin, *rows, end]) + content[last:]


def git_bytes(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args], stderr=subprocess.DEVNULL)


C_TOKEN = re.compile(r"""
    (?P<comment>//[^\n]*|/\*.*?\*/)
  | (?P<newline>\n)
  | (?P<space>[ \t\f\v\r]+)
  | (?P<literal>(?:u8|[uUL])?"(?:\\.|[^"\\\n])*"|(?:u8|[uUL])?'(?:\\.|[^'\\\n])*')
  | (?P<number>\.?\d(?:[eEpP][+-]|[\w.'])*)
  | (?P<word>[A-Za-z_]\w*)
  | (?P<punct>%:%:|\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[*/%+\-&^|]=|\#\#|<:|:>|<%|%>|%:|.)
""", re.S | re.X)


def c_tokens(data):
    """C tokens of a source file without its layout.

    Whitespace between tokens, line splices and whitespace inside comments are
    dropped; a newline is kept only where it ends a preprocessor directive.
    Literals and comment text are kept, so equal token lists mean the edit
    changed layout only (for example a clang-format run), never the code."""
    text = data.decode("utf-8", "surrogateescape").replace("\r\n", "\n").replace("\\\n", "")
    tokens, line_start, directive = [], True, False
    for match in C_TOKEN.finditer(text):
        kind, value = match.lastgroup, match.group()
        if kind == "space":
            continue
        if kind == "newline":
            if directive:
                tokens.append("\n")
            line_start, directive = True, False
            continue
        if kind == "comment":
            # A comment is whitespace to the preprocessor: it does not end the line start.
            tokens.append(re.sub(r"\s+", "", value))
            continue
        if line_start and value in ("#", "%:"):
            directive = True
        tokens.append(value)
        line_start = False
    return tokens


class LayoutOnly:
    """Decide whether a covered file changed since a commit only in layout."""

    def __init__(self, root):
        self.root, self.cache, self.current, self.reader = root, {}, {}, None

    def blob(self, commit, path):
        if self.reader is None:
            self.reader = subprocess.Popen(["git", "-C", str(self.root), "cat-file", "--batch"],
                                           stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.reader.stdin.write(f"{commit}:{path}\n".encode("utf-8"))
        self.reader.stdin.flush()
        header = self.reader.stdout.readline().split()
        if len(header) != 3 or header[1] != b"blob":
            return None
        data = self.reader.stdout.read(int(header[2]))
        self.reader.stdout.read(1)
        return data

    def __call__(self, commit, path):
        if not path.endswith((".c", ".h")):
            return False
        key = (commit, path)
        if key not in self.cache:
            source = self.root / path
            if path not in self.current:
                self.current[path] = c_tokens(source.read_bytes()) if source.is_file() else None
            old = self.blob(commit, path)
            self.cache[key] = old is not None and self.current[path] is not None and c_tokens(old) == self.current[path]
        return self.cache[key]

    def close(self):
        if self.reader is not None:
            self.reader.stdin.close()
            self.reader.wait()
            self.reader = None


def coverage(root, records, *, history=True):
    policy = read_json(root / "docs/proof-coverage-policy.json")
    features = read_json(root / "docs/feature-status.yml")
    if set(policy) != {entry["feature"] for entry in features}:
        raise ValueError("Proof coverage policy must scope every feature")
    captures = {"proofs/" + name: (record, commits) for name, record, _, commits in records}
    rows = {}
    layout_only = LayoutOnly(root)
    try:
        for feature in features:
            rows[feature["feature"]] = coverage_row(root, policy, feature, captures, history, layout_only)
    finally:
        layout_only.close()
    return {"schema": 1, "features": rows}


def coverage_row(root, policy, feature, captures, history, layout_only):
    name = feature["feature"]
    paths = policy[name]
    if not isinstance(paths, list) or not paths or not all(text_field(path) and (root/path).exists() and
                (root/path).resolve().is_relative_to(root) for path in paths):
        raise ValueError(f"{name}: invalid proof coverage paths")
    files = git_bytes(root, "ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", *paths)
    digest = hashlib.sha256()
    for path in sorted(set(files.split(b"\0")) - {b""}):
        source = root / path.decode("utf-8")
        if source.is_file():
            digest.update(path+b"\0"+hashlib.sha256(source.read_bytes().replace(b"\r\n", b"\n")).digest())
    references = [ref["path"].split("#", 1)[0] for ref in feature["proofs"]]
    physical = [(path, *captures[path]) for path in references if path in captures]
    row = {"maturity": feature["maturity"], "source_sha256": digest.hexdigest(),
           "physical_captures": len(physical), "documentation_links": len(references)-len(physical)}
    if not history:
        return row
    row.update(last_capture=None, capture_commit=None, status="no-physical-capture", changed_files=None)
    if not physical:
        return row
    path, record, commits = max(physical, key=lambda item: (item[1]["date"], item[0]))
    revision = record["commit"] or (next(iter(commits)) if len(commits)==1 else None)
    row.update(last_capture=path, capture_date=record["date"], capture_commit=revision, status="unrecorded-commit")
    if not revision:
        return row
    try:
        commit = git_bytes(root, "rev-parse", "--verify", revision.removesuffix("-dirty")+"^{commit}").decode().strip()
    except subprocess.CalledProcessError:
        row["status"] = "commit-unavailable"
        return row
    changes = [item.decode("utf-8") for item in
               git_bytes(root, "diff", "--name-only", "-z", commit, "--", *paths).split(b"\0") if item]
    # A C file whose tokens are unchanged (a formatting run, re-indented
    # comments) has the same code as the captured build, so it is not counted.
    row["changed_files"] = sum(not layout_only(commit, item) for item in changes)
    row["status"] = ("dirty-capture" if revision.endswith("-dirty") else
                     "stale" if row["changed_files"] else "current")
    return row

def verify_coverage(root, records, update=False, fingerprints_only=False):
    policy = root / "docs/proof-coverage-policy.json"
    if not policy.exists():
        return
    path = root / "docs/proof-coverage.json"
    shallow = git_bytes(root, "rev-parse", "--is-shallow-repository").strip()==b"true"
    history = not (fingerprints_only or shallow)
    observed = coverage(root, records, history=history)
    if update:
        if not history:
            raise ValueError("Full Git history is required to regenerate proof coverage")
        path.write_text(json.dumps(observed, indent=2)+"\n", encoding="utf-8", newline="\n")
        return
    saved = read_json(path)
    if not history:
        saved = {"schema": saved["schema"], "features": {name: {key: row[key] for key in observed["features"][name]}
                 for name, row in saved["features"].items()}}
    if saved != observed:
        raise ValueError("Proof coverage drift: run scripts/verify-proof.ps1 -All -Update and review stale evidence")


def verify(root, update=False):
    # Windows may expand an 8.3 temporary-directory alias during resolve().
    # Resolve the root as well as its targets before checking containment.
    root = root.resolve()
    captures = load_captures(root)
    # The README hardware column is rendered from proof-coverage.json, so
    # check or refresh that file before generating the tables.
    verify_coverage(root, captures, update)
    outputs = [
        (root / "proofs/README.md", "verify-proof", capture_table(captures)),
        (root / TABLE_PATH, "feature-status", feature_table(root, captures)),
        (root / "README.md", "feature-summary", feature_summary(root)),
    ]
    mismatches = []
    for path, marker, rows in outputs:
        old, new = generated(path, marker, rows)
        if old != new:
            if update:
                path.write_text(new, encoding="utf-8", newline="\n")
            else:
                mismatches.append(path.relative_to(root).as_posix())
    if mismatches:
        raise ValueError("Generated documentation drift in " + ", ".join(mismatches)
                         + ". Run scripts/verify-proof.ps1 -All -Update.")
    return len(captures)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--update", action="store_true", help="Regenerate both Markdown tables")
    parser.add_argument("--links-only", action="store_true", help="Validate evidence links and coverage fingerprints")
    args = parser.parse_args()
    if args.links_only:
        records = load_captures(ROOT)
        feature_table(ROOT, records)
        verify_coverage(ROOT, records, fingerprints_only=True)
        print("PASS: evidence links and coverage fingerprints.")
        return
    count = verify(ROOT, args.update)
    print(f"PASS: {count}/{count} captures classified. "
          "The capture matrix and feature status table match their sources.")


if __name__ == "__main__":
    try:
        main()
    except (AttributeError, OSError, TypeError, ValueError) as error:
        sys.exit(f"Proof index: {error}")
