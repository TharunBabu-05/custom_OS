"""Sign files from a verified Pi release ZIP for an existing A/B installation."""
import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

MANIFEST = runpy.run_path(str(Path(__file__).with_name("release-manifest.py")))
REPOSITORY = runpy.run_path(str(Path(__file__).with_name("build-repository.py")))
FILES = ("OUROS.IMG", "SHELL.ELF", "FSCHK.ELF", "NSCHK.ELF", "FORKCHK.ELF", "CONTAIN.ELF")


def prepare(archive, sidecar, sequence, directory, *, signer=None):
    with tempfile.TemporaryDirectory(dir=directory.parent) as temp:
        scratch = Path(temp)
        release = MANIFEST["verify"](archive, sidecar, "pi5", scratch)
        fat = MANIFEST["FAT"]
        files = []
        with (scratch / release["disk"]).open("rb") as image:
            boot = fat["Fat"](image, *fat["partition"](fat["read"](image, 0), 0)[1:])
            for name in FILES:
                base, extension = name.split(".")
                payload = boot.contents(f"{base:<8}{extension}".encode("ascii"))
                path = scratch / name
                path.write_bytes(payload)
                files.append(f"{name}={path}")
        # Keep installer and firmware configuration on the existing media.
        # Enter the monitor so UART can capture the candidate before EL0 runs.
        cmdline = scratch / "CMDLINE.TXT"
        cmdline.write_bytes(b"ouros.startup=monitor\n")
        files.append(f"CMDLINE.TXT={cmdline}")
        openssl = REPOSITORY["default_openssl"]()
        if signer is None:
            signer = scratch / "fixture.pem"
            subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                            "-out", signer], check=True, capture_output=True)
        bundle, pin = REPOSITORY["build_release"](files, sequence, "aarch64", signer, openssl)
        directory.mkdir(exist_ok=False)
        (directory / "RELNEXT.ORB").write_bytes(bundle)
        (directory / "TRIALKEY.TXT").write_text(pin+"\n", encoding="ascii")
    print(f"Prepared signed sequence {sequence}, kernel {release['boot_kernels']['1']}, signer {pin}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zip", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("directory", type=Path, help="New output directory under an existing parent")
    parser.add_argument("--sequence", type=int, required=True, help="Sequence greater than the Pi's active_seq")
    parser.add_argument("--signer", type=Path, help="Use an enrolled signer. Otherwise generate a temporary trial signer.")
    args = parser.parse_args()
    if not 1 <= args.sequence <= 0xffffffff:
        parser.error("sequence must be between 1 and 4294967295")
    prepare(args.zip, args.manifest, args.sequence, args.directory, signer=args.signer)


if __name__ == "__main__":
    main()
