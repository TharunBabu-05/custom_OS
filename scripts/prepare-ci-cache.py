"""Populate or verify the hash-locked Python wheel cache for CI replay."""

import argparse
import hashlib
import json
from pathlib import Path
from urllib.request import urlopen


ROOT = Path(__file__).resolve().parents[1]


def prepare(directory, offline):
    directory.mkdir(parents=True, exist_ok=True)
    for requirement in (ROOT / "scripts/ci-python-requirements.txt").read_text().splitlines():
        package, digest = requirement.split(" --hash=sha256:")
        name, version = package.split("==")
        wheels = list(directory.glob(f"{name.replace('-', '_')}-{version}-*.whl"))
        if not wheels:
            if offline:
                raise ValueError(f"Offline dependency missing: {package}")
            with urlopen(f"https://pypi.org/pypi/{name}/{version}/json", timeout=30) as response:
                files = json.load(response)["urls"]
            wheel = next(item for item in files if item["digests"]["sha256"] == digest)
            with urlopen(wheel["url"], timeout=60) as response:
                data = response.read()
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError(f"Downloaded dependency checksum mismatch: {package}")
            path = directory / wheel["filename"]
            path.write_bytes(data)
            wheels = [path]
        if len(wheels) != 1 or hashlib.sha256(wheels[0].read_bytes()).hexdigest() != digest:
            raise ValueError(f"Cached dependency checksum mismatch: {package}")
        print(f"Verified {package}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=ROOT / ".dist/python-wheels")
    parser.add_argument("--offline", action="store_true")
    args = parser.parse_args()
    prepare(args.directory, args.offline)
