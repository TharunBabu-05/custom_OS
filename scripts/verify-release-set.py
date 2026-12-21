"""Verify an SDK ZIP and all four release ZIPs and sidecars offline."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import tempfile
from zipfile import BadZipFile, ZipFile

TOOLS = runpy.run_path(str(Path(__file__).with_name("release-manifest.py")))


def safe_member(name):
    parts = name.split("/")
    return all(TOOLS["safe_filename"](part) for part in parts)


def sdk_inventory(path):
    with ZipFile(path) as archive:
        entries = archive.infolist()
        names = {entry.filename for entry in entries}
        folded = {name.casefold() for name in names}
        if len(folded) != len(entries) or any(
                entry.is_dir() or entry.file_size > 32*1024*1024 or not safe_member(entry.filename) or
                any("/".join(entry.filename.casefold().split("/")[:i]) in folded
                    for i in range(1, len(entry.filename.split("/")))) for entry in entries):
            raise ValueError("SDK has invalid ZIP members")
        if archive.getinfo("sdk.json").file_size > 1024*1024:
            raise ValueError("oversized SDK manifest")
        sdk = json.loads(archive.read("sdk.json"))
        hashes = sdk["sha256"]
        arches = set(TOOLS["MACHINES"])
        if (sdk["sdk_version"] != TOOLS["SDK_VERSION"] or sdk["syscall_abi"] != TOOLS["SYSCALL_ABI"] or
                sdk["source_revision"] != sdk["source"]["revision"] or
                len(sdk["targets"]) != len(arches) or set(sdk["targets"]) != arches or
                names != {"sdk.json", *hashes}):
            raise ValueError("SDK inventory, ABI or source does not match its payloads")
        for name, digest in hashes.items():
            with archive.open(name) as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                    raise ValueError(f"SDK payload hash mismatch: {name}")
        return sdk


def verify_set(directory, sdk_path):
    try:
        sdk_sha = TOOLS["sha"](sdk_path)
        sdk = sdk_inventory(sdk_path)
    except (OSError, ValueError, TypeError, KeyError, BadZipFile) as error:
        raise ValueError(f"SDK {sdk_path}: {error}") from error
    sidecars = {}
    for sidecar in directory.rglob("*.manifest.json"):
        target = json.loads(sidecar.read_text(encoding="utf-8"))["target"]
        if target not in TOOLS["TARGETS"]:
            raise ValueError(f"unexpected release target {target}")
        if target in sidecars:
            raise ValueError(f"{target}: multiple release sidecars")
        sidecars[target] = sidecar
    archives, manifests = {}, {}
    for target in TOOLS["TARGETS"]:
        try:
            if target not in sidecars:
                raise ValueError("missing release sidecar")
            sidecar = sidecars[target]
            manifest_sha = TOOLS["sha"](sidecar)
            archive = sidecar.with_name(sidecar.name.removesuffix(".manifest.json") + ".zip")
            with tempfile.TemporaryDirectory() as tmp:
                release = TOOLS["verify"](archive, sidecar, target, Path(tmp), sdk["source"])
            if release["schema"] != 3:
                raise ValueError("expected release provenance")
            identifier = release["provenance"]["sdk"]
            if identifier["projection_sha256"] != TOOLS["sdk_projection"](sdk["sha256"], identifier["architecture"]):
                raise ValueError("SDK target payloads differ from the image build inputs")
            if TOOLS["sha"](sidecar) != manifest_sha:
                raise ValueError("manifest changed during release verification")
            archives[target] = release["archive"]
            manifests[target] = manifest_sha
        except (OSError, ValueError, KeyError, TypeError, BadZipFile) as error:
            raise ValueError(f"{target}: {error}") from error
    if TOOLS["sha"](sdk_path) != sdk_sha:
        raise ValueError("SDK changed during verification")
    return {"source": sdk["source"], "sdk_sha256": sdk_sha, "targets": archives, "manifests": manifests}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    try:
        report = verify_set(args.directory, args.sdk)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError, KeyError, TypeError, BadZipFile) as error:
        parser.exit(1, f"Release set: {error}\n")
    print("PASS: SDK and four release archives match their inputs and payload hashes.")


if __name__ == "__main__":
    main()
