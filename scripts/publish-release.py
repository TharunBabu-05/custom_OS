"""Stage and publish release ZIPs, manifests, SDK, and checksums for GitHub Releases."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import re


ROOT = Path(__file__).resolve().parents[1]
VERIFY_SET = runpy.run_path(str(ROOT / "scripts/verify-release-set.py"))
SUMMARY_FILES = (
    "qualification.json",
    "benchmarks.json",
    "profile-inventory.json",
    "release-set.json",
    "matrix.md",
    "candidate/candidate.json",
    "candidate/handoff.md",
)


def file_sha256(path):
    """Compute hex SHA-256 of a file using streaming reads."""
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 16), b""):
            digest.update(chunk)
    return digest.hexdigest()


def discover_sdk(release_dir, explicit_sdk=None):
    """Locate the single release SDK ZIP in release_dir unless given explicitly."""
    if explicit_sdk is not None:
        if not explicit_sdk.is_file():
            raise ValueError(f"Missing release SDK: {explicit_sdk}")
        return explicit_sdk
    matches = sorted(release_dir.rglob("OurOS-SDK-v1.zip"))
    if len(matches) != 1:
        raise ValueError(f"Expected exactly one OurOS-SDK-v1.zip under {release_dir}, found {len(matches)}")
    return matches[0]


def discover_archives(release_dir):
    """Collect the four verified target ZIP + sidecar pairs from release_dir."""
    pairs = {}
    for sidecar in sorted(release_dir.rglob("*.manifest.json")):
        manifest = json.loads(sidecar.read_text(encoding="utf-8"))
        target = manifest.get("target")
        if target in VERIFY_SET["TOOLS"]["TARGETS"]:
            archive = sidecar.with_name(manifest["archive"]["name"])
            pairs[target] = (sidecar, archive)
    return pairs


def stage_release(release_dir, summary_dir, output_dir, *, sdk_path=None, tag=None):
    """Verify release artifacts offline and stage immutable assets + SHA256SUMS for release upload."""
    sdk = discover_sdk(release_dir, sdk_path)
    verified = VERIFY_SET["verify_set"](release_dir, sdk)
    archives = discover_archives(release_dir)

    if output_dir.exists():
        raise ValueError(f"Choose a new staging output directory: {output_dir}")
    assets_dir = output_dir / "assets"
    assets_dir.mkdir(parents=True, exist_ok=True)

    staged = {}
    def copy_asset(source, target_name=None):
        name = target_name or source.name
        destination = assets_dir / name
        if destination.exists():
            raise ValueError(f"Duplicate release asset filename: {name}")
        shutil.copy2(source, destination)
        staged[name] = {
            "name": name,
            "bytes": destination.stat().st_size,
            "sha256": file_sha256(destination),
        }

    copy_asset(sdk)
    if staged[sdk.name]["sha256"] != verified["sdk_sha256"]:
        raise ValueError("SDK changed after verification")
    for target in VERIFY_SET["TOOLS"]["TARGETS"]:
        sidecar, archive = archives[target]
        copy_asset(archive)
        copy_asset(sidecar)
        if (staged[archive.name]["sha256"] != verified["targets"][target]["sha256"] or
                staged[sidecar.name]["sha256"] != verified["manifests"][target]):
            raise ValueError(f"{target} changed after verification")

    for rel in SUMMARY_FILES:
        src = summary_dir / rel
        if src.is_file():
            copy_asset(src, Path(rel).name)

    # Bind the actual verified source, target build records, firmware pins,
    # and staged payload digests into a portable release BOM.
    sdk_inventory = VERIFY_SET["sdk_inventory"](sdk)
    version_header = (ROOT / "include/sdk_version.h").read_text(encoding="utf-8")
    minor = int(re.search(r"^#define OUROS_SYSCALL_ABI_MINOR (\d+)$", version_header, re.M)[1])
    setup = (ROOT / "scripts/setup-windows.ps1").read_text(encoding="utf-8")
    arm_sha = re.search(r"'([0-9A-Fa-f]{64})'\) \{ throw 'Pinned GNU toolchain checksum mismatch'", setup)
    if not arm_sha:
        raise ValueError("Missing pinned Arm toolchain checksum")
    bom = {
        "format": "OurOS-release-sbom-v1",
        "source": verified["source"],
        "abi": {"major": sdk_inventory["syscall_abi"], "minor": minor},
        "sdk": {"version": sdk_inventory["sdk_version"], "sha256": verified["sdk_sha256"]},
        "toolchain_pins": {"windows_arm_gnu_sha256": arm_sha[1].lower()},
        "firmware_pins": {name: json.loads((ROOT / path).read_text(encoding="utf-8")) for name, path in
                          (("pi5", "boot/rpi5/assets.json"), ("wifi", "boot/wifi/assets.json"))},
        "targets": {target: json.loads((assets_dir / sidecar.name).read_text(encoding="utf-8"))["provenance"]
                    for target, (sidecar, _) in archives.items()},
        "assets": [staged[name] for name in sorted(staged)],
    }
    bom_path = output_dir / "release-sbom.json"
    bom_path.write_text(json.dumps(bom, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    copy_asset(bom_path)
    checksum_lines = [f"{staged[name]['sha256']}  {name}" for name in sorted(staged)]
    (assets_dir / "SHA256SUMS.txt").write_text("\n".join(checksum_lines) + "\n", encoding="utf-8", newline="\n")

    revision = verified["source"]["revision"]
    metadata = {
        "format": "OurOS-github-release-v1",
        "tag": tag or f"rev-{revision[:12]}",
        "source": verified["source"],
        "sdk_sha256": verified["sdk_sha256"],
        "targets": verified["targets"],
        "assets": [staged[name] for name in sorted(staged)],
        "checksums_file": "SHA256SUMS.txt",
    }
    (output_dir / "release-manifest.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")

    notes = [
        f"# OurOS Release ({metadata['tag']})",
        "",
        f"- Source revision: `{revision}`",
        f"- SDK archive: `{sdk.name}` (`{verified['sdk_sha256']}`)",
        "",
        "## Target Archives",
        "",
        "| Target | Archive | Manifest SHA-256 |",
        "| --- | --- | --- |",
    ]
    for target, row in verified["targets"].items():
        notes.append(f"| {target} | `{row['name']}` | `{verified['manifests'][target]}` |")
    notes += ["", "## Verification", "", "- Verify downloaded files against `SHA256SUMS.txt` before extracting `.img` payloads.", ""]
    (output_dir / "release-notes.md").write_text("\n".join(notes), encoding="utf-8", newline="\n")
    return metadata


def publish_release(output_dir, tag, *, repo=None, dry_run=False):
    """Upload staged GitHub Release assets with gh CLI."""
    assets_dir = output_dir / "assets"
    notes_file = output_dir / "release-notes.md"
    metadata = json.loads((output_dir / "release-manifest.json").read_text(encoding="utf-8"))
    if metadata["tag"] != tag:
        raise ValueError("Requested tag differs from the staged release tag")
    expected = {row["name"]: row for row in metadata["assets"]}
    files = sorted(str(p) for p in assets_dir.iterdir() if p.is_file())
    if {Path(p).name for p in files} != {*expected, "SHA256SUMS.txt"}:
        raise ValueError("Staged release asset inventory changed")
    for name, row in expected.items():
        path = assets_dir / name
        if path.stat().st_size != row["bytes"] or file_sha256(path) != row["sha256"]:
            raise ValueError(f"Staged release asset changed: {name}")
    checksums = "\n".join(f"{expected[name]['sha256']}  {name}" for name in sorted(expected)) + "\n"
    if (assets_dir / "SHA256SUMS.txt").read_text(encoding="utf-8") != checksums:
        raise ValueError("Staged checksum list changed")
    if not files or not notes_file.is_file():
        raise ValueError(f"Missing staged release assets in {output_dir}")
    repo_args = ["--repo", repo] if repo else []
    view_cmd = ["gh", "release", "view", tag, *repo_args]
    upload_cmd = ["gh", "release", "upload", tag, *files, *repo_args]
    create_cmd = ["gh", "release", "create", tag, *files, "--title", f"OurOS {tag}",
                  "--notes-file", str(notes_file), "--verify-tag", *repo_args]
    if dry_run:
        return {"mode": "dry-run", "tag": tag, "view_cmd": view_cmd,
                "create_cmd": create_cmd, "upload_cmd": upload_cmd, "asset_count": len(files)}
    exists = subprocess.run(view_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    cmd = upload_cmd if exists else create_cmd
    subprocess.run(cmd, check=True)
    return {"mode": "uploaded" if exists else "created", "tag": tag, "asset_count": len(files)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("stage", "publish"):
        cmd = sub.add_parser(name)
        cmd.add_argument("release_dir", type=Path)
        cmd.add_argument("summary_dir", type=Path)
        cmd.add_argument("--output", type=Path, required=True)
        cmd.add_argument("--sdk", type=Path)
        cmd.add_argument("--tag")
        if name == "publish":
            cmd.add_argument("--repo")
            cmd.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    try:
        metadata = stage_release(args.release_dir, args.summary_dir, args.output,
                                 sdk_path=args.sdk, tag=args.tag)
        if args.command == "publish":
            tag = args.tag or metadata["tag"]
            result = publish_release(args.output, tag, repo=args.repo, dry_run=args.dry_run)
            print(f"PASS: GitHub Release {result['mode']} for {tag} ({result['asset_count']} assets).")
        else:
            print(f"PASS: staged {len(metadata['assets'])} GitHub Release assets in {args.output}.")
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Release publish failed: {error}")


if __name__ == "__main__":
    main()
