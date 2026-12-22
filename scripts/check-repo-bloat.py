"""Ensure no new binary .zip or .img archives are tracked or unignored."""
import argparse
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
ALLOWLIST_PATH = ROOT / "boards/legacy-zip-allowlist.txt"
BINARY_EXTENSIONS = (".zip", ".img")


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
    return len(tracked_zip)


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
    status = subprocess.check_output(["git", "status", "--porcelain"], cwd=root, text=True).splitlines()
    check_status_lines(status)
    check_gitignore_rules(root)
    return zip_count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    try:
        zip_count = run_check()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Repo bloat check failed: {error}")
    print(f"PASS: no new .zip or .img files tracked (.img=0, legacy .zip={zip_count}, .gitignore enforced).")


if __name__ == "__main__":
    main()
