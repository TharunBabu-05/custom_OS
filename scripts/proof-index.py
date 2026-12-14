"""Validate the archived Pi transcripts and render the proof and feature tables."""

import argparse
from collections import Counter
from datetime import date
import hashlib
import json
from pathlib import Path
import re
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


def feature_table(root, records):
    source = root / "docs/feature-status.yml"
    # This file uses the JSON subset of YAML so the check needs only Python.
    entries = read_json(source)
    names = set()
    capture_names = {entry[0] for entry in records}
    rows = [
        "Maturity describes the scope in each row. A QEMU result covers the emulator setup shown. "
        "[Status source](docs/feature-status.yml) · [Pi 5 capture matrix](proofs/README.md#capture-verification-matrix)",
        "",
    ]
    rows += [f"- **{level}**. {description}" for level, description in LEVELS.items()]
    rows += ["", "| Feature | Maturity | Verified scope or current gap | Evidence |", "| --- | --- | --- | --- |"]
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
            links.append(f"[{cell(ref['label'])}]({quote(ref['path'], safe='/#')})")
        rows.append(f"| {cell(feature)} | **{level}** | {cell(scope)} | {' · '.join(links)} |")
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


def verify(root, update=False):
    # Windows may expand an 8.3 temporary-directory alias during resolve().
    # Resolve the root as well as its targets before checking containment.
    root = root.resolve()
    captures = load_captures(root)
    outputs = [
        (root / "proofs/README.md", "verify-proof", capture_table(captures)),
        (root / "README.md", "feature-status", feature_table(root, captures)),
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
    args = parser.parse_args()
    count = verify(ROOT, args.update)
    print(f"PASS: {count}/{count} captures classified. "
          "The capture matrix and feature status table match their sources.")


if __name__ == "__main__":
    try:
        main()
    except (AttributeError, OSError, TypeError, ValueError) as error:
        sys.exit(f"Proof index: {error}")
