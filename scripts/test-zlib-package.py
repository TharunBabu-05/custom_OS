"""Qualify the pinned upstream zlib example and a signed persistence service."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import zlib
from zipfile import ZIP_DEFLATED, ZipFile

ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
SCALE = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
REPO = SDK["REPO"]


def run(work, logs, package_out):
    sample = ROOT / "build/zlib-port"
    openssl = REPO["default_openssl"]()
    key = work / "test.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    manifest = work / "catalog.json"
    manifest.write_text(json.dumps({"packages": [{
        "name": "zlibsvc", "version": "1", "arch": "aarch64",
        "files": {"main.elf": str(sample / "ZPERSIST.ELF"), "license.txt": str(sample / "ZLIBLIC.TXT")},
    }]}), encoding="utf-8")
    data, pin = REPO["build"](manifest, key, openssl, force_v2=True)
    repo = work / "ZLIB.OPR"
    repo.write_bytes(data)
    source, disk = work / "source.img", work / "data.img"
    SDK["make_disk"]("aarch64", source, [repo, sample / "ZEXAMPLE.ELF", ROOT / "build/apps/LIBC.SO",
                                      ROOT / "build/apps/LD-OUROS.SO", ROOT / "build/apps/OSCTL.ELF"])
    SDK["V7"]["format_copy"](source, disk, 32, path_cow=True)
    with SCALE["boot_v7"](disk, logs / "install.log") as guest:
        SCALE["shell_v7"](guest)
        guest.app("run -t 30 /boot/ZEXAMPLE.ELF /data/example.gz", r"^zlib version 1\.4", timeout=45)
        guest.expect("write /data/zlib-fixture.z pending && echo fixture-ready", "^fixture-ready$")
        guest.app("run /boot/OSCTL.ELF chown 1001 1002 /data/zlib-fixture.z")
        guest.expect("exit", "App resources restored")
        guest.expect(f"pkgtrust {pin}", "Package signing key pinned")
        guest.expect("pkginstall /boot/ZLIB.OPR zlibsvc 1", "Package ready zlibsvc 1")
        guest.expect("pkgservice zlibsvc 1001 1002 256 1", "Package service started")
        for _ in range(20):
            status = guest.expect("svc status zlibsvc", r"^Service name=zlibsvc .*").group()
            if "active=no" in status:
                if "last_code=0 cleanup=ok" not in status:
                    raise RuntimeError(status)
                break
        else:
            raise RuntimeError("The zlib service did not exit")
        guest.expect("fileinfo", "Open files: 0/16")
        guest.poweroff()
    with SCALE["boot_v7"](disk, logs / "reopen.log") as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
        guest.poweroff()
    result, _ = SCALE["read_file"](disk, "zlib-fixture.z")
    expected = b"OurOS upstream zlib persistent fixture\n"
    if hashlib.sha256(zlib.decompress(result)).digest()!=hashlib.sha256(expected).digest():
        raise RuntimeError("Reopened compressed fixture does not match")
    if package_out:
        with ZipFile(package_out, "x", compression=ZIP_DEFLATED) as archive:
            archive.write(repo, "ZLIB.OPR")
            archive.write(sample / "ZLIBLIC.TXT", "LICENSE.txt")
            archive.writestr("TRUST.TXT", pin+"\n")
        with ZipFile(package_out) as archive:
            if archive.testzip() or archive.read("ZLIB.OPR")!=data:
                raise RuntimeError("Signed package ZIP verification failed")
    print("PASS: AArch64 upstream zlib example and signed service with persistent, independently decoded output.")


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--logs", type=Path, default=ROOT / "build/zlib-package")
    cli.add_argument("--package-out", type=Path, help="Write a signed test package ZIP after verification")
    args = cli.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.logs) as directory:
        run(Path(directory), args.logs, args.package_out)
