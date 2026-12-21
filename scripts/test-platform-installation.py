"""Rehearse authenticated factory install and separate staging on disposable disks."""
import argparse
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
STAGE = runpy.run_path(str(ROOT / "scripts/stage-release.py"))
INSTALL = STAGE["INSTALL"]
CROSS = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))


def rehearsal(profile, archive, manifest, kernel, compiler, output):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        directory = Path(raw)
        public, key, signature = (directory / name for name in ("public.pem", "fixture.pem", "release.sig"))
        openssl = INSTALL["REPOSITORY"]["default_openssl"]()
        for command in (("ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key),
                        ("pkey", "-in", key, "-pubout", "-out", public),
                        ("dgst", "-sha256", "-sign", key, "-out", signature, manifest)):
            subprocess.run([openssl, *command], check=True, capture_output=True)
        extracted = directory / "extracted"
        extracted.mkdir()
        _, image, _ = INSTALL["authenticated_release"](archive, manifest, signature, public, profile, extracted)
        target, sibling = directory / "target.img", directory / "sibling.img"
        with target.open("xb") as stream:
            stream.truncate(image.stat().st_size + 512)
        sibling.write_bytes(b"unrelated volume".ljust(512, b"\0"))
        sibling_before = sibling.read_bytes()
        identity = str(target.resolve())

        def install(fixtures, **options):
            return INSTALL["install"](archive, manifest, signature, public, fixtures, identity, identity,
                                      compiler, profile=profile, **options)

        try:
            install([target, target], apply=True)
        except ValueError as error:
            assert "stable ID" in str(error), error
        else:
            raise AssertionError("ambiguous target selected")
        before = INSTALL["MANIFEST"]["sha"](target)
        assert install([target, sibling])["layout"]["data_partition"] == 2
        assert INSTALL["MANIFEST"]["sha"](target) == before
        assert install([target, sibling], apply=True)["status"] == "READBACK VERIFIED"
        assert install([target, sibling], verify=True)["status"] == "SIGNED FACTORY IMAGE VERIFIED"
        with target.open("r+b") as stream:
            stream.seek(1024)
            old = stream.read(1)
            stream.seek(1024)
            stream.write(bytes([old[0] ^ 1]))
        try:
            install([target, sibling], verify=True)
        except ValueError as error:
            assert "bytes differ" in str(error), error
        else:
            raise AssertionError("installed image tampering accepted")
        with target.open("r+b") as stream:
            stream.seek(1024)
            stream.write(old)
        if profile == "x86_64":
            with (output / "uefi.log").open("w", encoding="utf-8") as log:
                subprocess.run([sys.executable, ROOT / "scripts/test-qemu-platform.py", "uefi-pc", "--pc-root-image", target],
                               stdout=log, stderr=subprocess.STDOUT, check=True)
        with CROSS["start"](profile, target, output / "installed.log", kernel, serial_socket=True) as guest:
            CROSS["shell"](guest, profile, True)
            guest.expect("write /data/installed retained && echo saved", "^saved$")
            CROSS["stop"](guest, profile)
        known_good = INSTALL["MANIFEST"]["sha"](target)
        candidate = directory / "staged"
        stage = STAGE["stage"]

        def interrupt_before_publish(_disk, _compiler):
            raise InterruptedError("interrupted before candidate publication")

        with patch.dict(stage.__globals__, {"VERIFY_DATA": interrupt_before_publish}):
            try:
                stage(target, archive, manifest, signature, public, profile, candidate, compiler)
            except InterruptedError:
                assert not candidate.exists() and INSTALL["MANIFEST"]["sha"](target) == known_good
            else:
                raise AssertionError("interrupted candidate was published")
        trial = stage(target, archive, manifest, signature, public, profile, candidate, compiler)
        assert trial["status"] == "STAGED" and INSTALL["MANIFEST"]["sha"](target) == known_good
        assert trial["source_image_sha256"] == known_good
        assert trial["candidate_image_sha256"] == INSTALL["MANIFEST"]["sha"](candidate / "disk.img")
        for disk, name in ((candidate / "disk.img", "candidate"), (target, "fallback")):
            with CROSS["start"](profile, disk, output / f"{name}.log", kernel, serial_socket=True) as guest:
                CROSS["shell"](guest, profile, True)
                guest.expect("cat /data/installed", "^retained(?:\\s*user:.*)?$")
                CROSS["stop"](guest, profile)
        assert sibling.read_bytes() == sibling_before
    print(f"PASS: {profile} authenticated install, tamper detection, interrupted staging and fallback data.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=CROSS["ARCH"])
    for name in ("archive", "manifest", "kernel", "host-compiler", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    rehearsal(args.profile, args.archive.resolve(), args.manifest.resolve(), args.kernel.resolve(),
              args.host_compiler.resolve(), args.output.resolve())
