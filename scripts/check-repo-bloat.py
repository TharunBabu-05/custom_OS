"""Ensure no new binary .zip or .img archives are tracked or unignored."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import quote
from urllib.request import urlopen


ROOT = Path(__file__).resolve().parents[1]
ALLOWLIST_PATH = ROOT / "boards/legacy-zip-allowlist.txt"
BINARY_EXTENSIONS = (".zip", ".img")
RETIREMENT_PATH = ROOT / "boards/archive-retirement.json"
LEGACY_RELEASE = "https://github.com/TharunBabu-05/custom_OS/releases/download/legacy-archives-v1"


def load_allowlist(path=ALLOWLIST_PATH):
    """Return the frozen set of pre-existing legacy .zip paths preserved in Git."""
    if not path.is_file():
        raise ValueError(f"Missing legacy archive allowlist: {path}")
    return {line.strip() for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")}


def check_tracked_archives(tracked_files, allowlist):
    """Reject any tracked .img files or .zip files absent from the legacy allowlist."""
    tracked_img = sorted(p for p in tracked_files if p.lower().endswith(".img"))
    if tracked_img:
        raise ValueError(f"Tracked disk image(s) prohibited: {', '.join(tracked_img[:5])}")
    tracked_zip = sorted(p for p in tracked_files if p.lower().endswith(".zip"))
    unexpected = [p for p in tracked_zip if p not in allowlist]
    if unexpected:
        raise ValueError(
            f"Newly tracked ZIP archive(s) prohibited (use GitHub Releases): {', '.join(unexpected[:5])}")
    if allowlist != set(tracked_zip):
        raise ValueError("Legacy allowlist must shrink with the tracked archive inventory")
    return len(tracked_zip)


def archive_digest(root, name):
    # Hash the tracked blob. This works even if a legacy ZIP is locked by a
    # Windows archive viewer and checks what Git would actually publish.
    with subprocess.Popen(["git", "cat-file", "blob", ":"+name], cwd=root, stdout=subprocess.PIPE) as process:
        digest=hashlib.sha256()
        size=0
        for chunk in iter(lambda: process.stdout.read(1024*1024), b""):
            digest.update(chunk);size+=len(chunk)
        if process.wait():
            raise ValueError(f"Cannot read tracked archive {name}")
    return digest.hexdigest(),size


def prepare_retirement(root, allowlist):
    records=[]
    for name in sorted(allowlist):
        digest,size=archive_digest(root,name)
        records.append({"path": name, "sha256": digest, "bytes": size,
                        "url": LEGACY_RELEASE+"/"+quote(Path(name).name), "state": "retained"})
    return {"schema": 1, "archives": records}


def check_retirement(root, allowlist, manifest, *, remote=False):
    if manifest.get("schema") != 1 or not isinstance(manifest.get("archives"), list):
        raise ValueError("Invalid archive retirement manifest")
    retained, seen = set(), set()
    for row in manifest["archives"]:
        name = row["path"]
        if (name in seen or not re.fullmatch(r"image_files/[^/\\]+\.zip", name) or
                not re.fullmatch(r"[0-9a-f]{64}", row["sha256"]) or type(row["bytes"]) is not int or row["bytes"]<=0 or
                row["url"] != LEGACY_RELEASE+"/"+quote(Path(name).name)):
            raise ValueError(f"Invalid retirement record {name}")
        seen.add(name)
        if row["state"] == "retained":
            retained.add(name)
            digest,size=archive_digest(root,name)
            if size != row["bytes"] or digest!=row["sha256"]:
                raise ValueError(f"Historical archive digest changed: {name}")
        elif row["state"] == "retired":
            if row.get("verified_sha256") != row["sha256"]:
                raise ValueError(f"Missing verified remote checksum for {name}")
            if remote:
                with urlopen(row["url"], timeout=60) as response:
                    digest=hashlib.file_digest(response,"sha256").hexdigest()
                if digest!=row["sha256"]:
                    raise ValueError(f"Remote archived asset digest changed: {name}")
        else:
            raise ValueError(f"Invalid retirement state for {name}")
        sidecar = (root/name).with_suffix(".manifest.json")
        if sidecar.is_file():
            data=json.loads(sidecar.read_text(encoding="utf-8-sig"))
            archive=data.get("archive", {})
            if isinstance(archive,dict) and archive.get("name")==Path(name).name and archive.get("sha256", "").lower()!=row["sha256"]:
                raise ValueError(f"Historical archive sidecar differs: {name}")
    if retained != allowlist:
        raise ValueError("Retirement manifest retained records differ from the allowlist")


def remote_digest(url, fetch=urlopen):
    """SHA-256 and size of a hosted release asset; raises OSError when it is missing."""
    with fetch(url, timeout=120) as response:
        digest, size = hashlib.sha256(), 0
        for chunk in iter(lambda: response.read(1024*1024), b""):
            digest.update(chunk);size+=len(chunk)
    return digest.hexdigest(), size


def retire_verified(root=ROOT, *, fetch=urlopen, untrack=True):
    """Retire every retained archive whose release asset is uploaded and matches.

    ADR 0005: a tracked ZIP leaves the tree only after its bytes are verified at
    the release URL. Verified archives are marked retired, dropped from the
    allowlist, removed from the index (the local file is kept, and .gitignore
    ignores it), and Markdown links to them are pointed at the release URL.
    Missing assets are reported and left tracked; a checksum mismatch stops."""
    manifest_path = root / RETIREMENT_PATH.relative_to(ROOT)
    allowlist_path = root / ALLOWLIST_PATH.relative_to(ROOT)
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    allowlist = load_allowlist(allowlist_path)
    retired, missing = [], []
    for row in manifest["archives"]:
        if row["state"] != "retained":
            continue
        try:
            digest, size = remote_digest(row["url"], fetch)
        except OSError:
            missing.append(row["path"])
            continue
        if digest != row["sha256"] or size != row["bytes"]:
            raise ValueError(f"Release asset differs from the tracked archive: {row['path']}")
        row["state"], row["verified_sha256"] = "retired", digest
        allowlist.discard(row["path"])
        retired.append(row)
    if retired:
        manifest_path.write_text(json.dumps(manifest, indent=2)+"\n", encoding="utf-8", newline="\n")
        allowlist_path.write_text("".join(p+"\n" for p in sorted(allowlist)), encoding="utf-8", newline="\n")
        if untrack:
            for start in range(0, len(retired), 100):
                subprocess.run(["git", "rm", "--cached", "--quiet", "--", *(r["path"] for r in retired[start:start+100])],
                               cwd=root, check=True)
        urls = {r["path"]: r["url"] for r in retired}
        tracked = subprocess.check_output(["git", "ls-files", "-z", "--", "*.md"], cwd=root).decode("utf-8").split("\0")
        for rel in filter(None, tracked):
            path = root / rel
            text = path.read_text(encoding="utf-8")
            def link(match):
                target = Path(rel).parent.joinpath(match.group(2)).as_posix()
                parts = []
                for part in target.split("/"):
                    if part == "..":
                        parts.pop() if parts else None
                    elif part not in ("", "."):
                        parts.append(part)
                return match.group(1) + urls.get("/".join(parts), match.group(2)) + match.group(3)
            changed = re.sub(r"(\]\()([^)\s#]+\.zip)(\))", link, text)
            if changed != text:
                path.write_text(changed, encoding="utf-8", newline="")
    return [r["path"] for r in retired], missing


def check_status_lines(status_lines):
    """Reject staged or unignored working-tree .zip/.img additions."""
    bad = []
    for line in status_lines:
        if len(line) < 4:
            continue
        code = line[:2]
        path = line[3:].split(" -> ")[-1].strip()
        if any(path.lower().endswith(ext) for ext in BINARY_EXTENSIONS):
            if code == "??" or "A" in code or "C" in code:
                bad.append(f"{code} {path}")
    if bad:
        raise ValueError(f"Unignored or newly added binary archive(s): {', '.join(bad[:5])}")


def check_status_nul(raw_bytes):
    """Reject staged or unignored working-tree .zip/.img additions from `git status --porcelain -uall -z`."""
    tokens = raw_bytes.decode("utf-8", errors="surrogateescape").split("\0")
    lines = []
    i = 0
    while i < len(tokens):
        entry = tokens[i]
        i += 1
        if len(entry) < 4:
            continue
        code = entry[:2]
        path = entry[3:]
        if "R" in code or "C" in code:
            if i < len(tokens):
                i += 1
        lines.append(f"{code} {path}")
    check_status_lines(lines)


def check_gitignore_rules(root=ROOT):
    """Verify .gitignore rejects new .zip/.img files everywhere while keeping manifests."""
    ignored_probes = ("release.zip", "disk.img", "image_files/new-release.zip", "image_files/new-release.img")
    for probe in ignored_probes:
        result = subprocess.run(["git", "check-ignore", "--no-index", "-q", probe], cwd=root)
        if result.returncode != 0:
            raise ValueError(f".gitignore does not ignore new binary artifact: {probe}")
    manifest_probe = subprocess.run(
        ["git", "check-ignore", "--no-index", "-q", "image_files/example.manifest.json"], cwd=root)
    if manifest_probe.returncode == 0:
        raise ValueError(".gitignore must keep tracking image_files/*.manifest.json sidecars")


def run_check(root=ROOT, allowlist_path=ALLOWLIST_PATH):
    """Validate tracked files, index status, and .gitignore archive rules."""
    allowlist = load_allowlist(allowlist_path)
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=root).decode("utf-8").split("\0")
    tracked = [item for item in tracked if item]
    zip_count = check_tracked_archives(tracked, allowlist)
    status = subprocess.check_output(["git", "status", "--porcelain", "-uall", "-z"], cwd=root)
    check_status_nul(status)
    check_gitignore_rules(root)
    retirement = root / RETIREMENT_PATH.relative_to(ROOT)
    check_retirement(root, allowlist, json.loads(retirement.read_text(encoding="utf-8")))
    return zip_count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare-retirement", action="store_true", help="Record local archive hashes and proposed release URLs")
    parser.add_argument("--verify-remote", action="store_true", help="Download and check retired assets")
    parser.add_argument("--retire", action="store_true",
                        help="Retire every retained archive whose release asset is uploaded and verified")
    args = parser.parse_args()
    try:
        if args.retire:
            retired, missing = retire_verified()
            print(f"Retired {len(retired)} archives; {len(missing)} release assets are not uploaded yet.")
            if missing:
                print("Upload them first, for example: gh release create legacy-archives-v1 " + " ".join(missing[:3]) + " ...")
        if args.prepare_retirement:
            if RETIREMENT_PATH.exists():
                raise ValueError("Retirement manifest already exists; preserve historical records")
            RETIREMENT_PATH.write_text(json.dumps(prepare_retirement(ROOT,load_allowlist()),indent=2)+"\n",encoding="utf-8")
        zip_count = run_check()
        if args.verify_remote:
            check_retirement(ROOT,load_allowlist(),json.loads(RETIREMENT_PATH.read_text(encoding="utf-8")),remote=True)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Repo bloat check failed: {error}")
    print(f"PASS: no new .zip or .img files tracked (.img=0, legacy .zip={zip_count}, .gitignore enforced).")


if __name__ == "__main__":
    main()
