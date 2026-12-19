"""Build and compare verified release packages in independently staged roots."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = runpy.run_path(str(ROOT / "scripts/release-manifest.py"))
AB = MANIFEST["FAT"]


def pi_regions(disk):
    """Compare every byte except the partition holding disposable test signatures."""
    AB["verify_acceptance"](disk)
    with disk.open("rb") as stream:
        start, length = AB["partition"](AB["read"](stream, 0), 2)[1:]
        before = start*512
        after = (start+length)*512
        digest = hashlib.sha256()
        stream.seek(0)
        for _ in range(before//(1024**2)):
            digest.update(stream.read(1024**2))
        digest.update(stream.read(before%(1024**2)))
        stream.seek(after)
        for chunk in iter(lambda: stream.read(1024**2), b""):
            digest.update(chunk)
        return digest.hexdigest()


def inspect(target, output):
    manifest, = output.glob("*.manifest.json")
    archive = manifest.with_suffix("").with_suffix(".zip")
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        work = Path(scratch)
        row = MANIFEST["verify"](archive, manifest, target, work)
        payloads = row["payloads"]
        stable = ({"disk_excluding_exchange_sha256": pi_regions(work / row["disk"])}
                  if target == "pi5" else payloads)
        return {"source": row["source"], "provenance": row["provenance"], "archive": row["archive"],
                "payloads": payloads, "stable_payloads": stable}


def stage(path, files, timestamp, source_root):
    path.mkdir()
    for name in files:
        source, target = source_root / name, path / name
        if not source.is_file():
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        os.utime(target, (timestamp, timestamp))
    command = "param($link,$tools) New-Item -ItemType Junction -Path $link -Target $tools | Out-Null"
    # CMD's mklink would require assembling a shell-escaped command line.
    link = path / ".dist"
    env = {**os.environ, "OUROS_REPRO_LINK": str(link), "OUROS_REPRO_TOOLS": str(ROOT / ".dist")}
    subprocess.run(["powershell", "-NoProfile", "-Command",
                    "& {" + command + "} $env:OUROS_REPRO_LINK $env:OUROS_REPRO_TOOLS"],
                   env=env, check=True)
    return link


def reproduce(targets, output, release=None):
    git = MANIFEST["git"]
    files = sorted(set(git("ls-files", "--cached", "--others", "--exclude-standard", "-z",
                           "--", *MANIFEST["INPUTS"]).decode().split("\0")) - {""})
    files.append(".gitignore")
    canonical = MANIFEST["source_snapshot"]()
    env = {**os.environ, "GIT_DIR": git("rev-parse", "--absolute-git-dir").decode().strip(),
           "GIT_OPTIONAL_LOCKS": "0", "PYTHONDONTWRITEBYTECODE": "1",
           "SOURCE_DATE_EPOCH": os.environ.get("SOURCE_DATE_EPOCH", "1794096000")}
    if env.get("OUROS_CLANG"):
        env["OUROS_CLANG"] = str(Path(env["OUROS_CLANG"]).resolve(strict=True))
    outputs = {}
    with tempfile.TemporaryDirectory(prefix="release-repro-", dir=output) as raw:
        work = Path(raw)
        links = []
        try:
            links.append(stage(work / "a", files, 1640995200, ROOT))
            links.append(stage(work / "second-root", files, 1704067200, work / "a"))
            for link in links:
                root, label = link.parent, link.parent.name
                for target in targets:
                    subprocess.run([sys.executable, "scripts/test-release-package.py", "package", target,
                                    "--directory", str(output / label)], cwd=root,
                                   env={**env, "GIT_WORK_TREE": str(root)}, check=True)
                outputs[label] = {target: inspect(target, output / label / target) for target in targets}
        finally:
            for link in links:
                os.rmdir(link)
    results = {}
    for target in targets:
        first, second = (outputs[label][target] for label in ("a", "second-root"))
        fields = ("source", "provenance", "stable_payloads") if target == "pi5" else (
            "source", "provenance", "stable_payloads", "archive")
        mismatches = [key for key in fields if first[key] != second[key]]
        if any(row["source"] != canonical for row in (first, second)):
            mismatches.append("source snapshot differs from checkout")
        published = inspect(target, release / target) if release else None
        if published and any(first[key] != published[key] for key in fields):
            mismatches.append("release candidate differs from independent builds")
        results[target] = {"outcome": "FAIL" if mismatches else "PASS", "mismatches": mismatches,
                           "environment_differences": {"staged_paths": ["a", "second-root"],
                                                       "source_mtimes": [1640995200, 1704067200]},
                           "expected_variance": ("Disposable signing fixtures in the Pi exchange partition"
                                                 if target == "pi5" else None),
                           "first": first, "second": second,
                           "release_archive": published["archive"] if published else None}
    (output / "reproducibility.json").write_text(json.dumps(results, indent=2)+"\n", encoding="utf-8")
    for target, row in results.items():
        print(f"{target}: {row['outcome']}")
    return all(row["outcome"] == "PASS" for row in results.values())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--target", action="append", choices=MANIFEST["TARGETS"])
    parser.add_argument("--compare-release", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    raise SystemExit(not reproduce(tuple(dict.fromkeys(args.target or MANIFEST["TARGETS"])), output,
                                   args.compare_release))
