"""Rehearse the signed guided installer and offline reset on disposable files."""
import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INSTALL = runpy.run_path(str(ROOT / "scripts/install-pi5.py"))
RECOVERY = INSTALL["RECOVERY"]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
SHA = INSTALL["MANIFEST"]["sha"]


def rehearsal(archive, manifest, compiler, kernel, output):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        key, public, signature = (work / name for name in ("fixture.pem", "public.pem", "manifest.sig"))
        openssl = INSTALL["REPOSITORY"]["default_openssl"]()
        for arguments in (("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-out", key),
                          ("pkey", "-in", key, "-pubout", "-out", public),
                          ("dgst", "-sha256", "-sign", key, "-out", signature, manifest)):
            subprocess.run([openssl, *arguments], check=True, capture_output=True)
        with tempfile.TemporaryDirectory(dir=work) as extracted:
            release = INSTALL["MANIFEST"]["verify"](archive, manifest, "pi5", Path(extracted))
        size = release["payloads"][release["disk"]]["bytes"]
        target, other = work / "target.img", work / "other.img"
        for path in (target, other):
            with path.open("xb") as stream:
                stream.truncate(size + 512)
        with other.open("r+b") as stream:
            stream.write(b"untouched")
        identity = str(target.resolve())
        before, sibling = SHA(target), SHA(other)
        def invoke(fixtures, confirm=None, **kwargs):
            return INSTALL["install"](archive, manifest, signature, public, fixtures, identity, confirm, compiler, **kwargs)
        for fixtures, confirm in (([target, target], identity), ([target, other], "wrong-id")):
            try:
                invoke(fixtures, confirm, apply=True)
            except ValueError:
                pass
            else:
                raise AssertionError("ambiguous or unconfirmed target accepted")
            assert SHA(target) == before and SHA(other) == sibling
        signature.write_bytes(b"invalid")
        try:
            invoke([target, other], identity, apply=True)
        except subprocess.CalledProcessError:
            pass
        else:
            raise AssertionError("invalid detached signature accepted")
        assert SHA(target) == before and SHA(other) == sibling
        subprocess.run([openssl, "dgst", "-sha256", "-sign", key, "-out", signature, manifest], check=True)
        preview = invoke([target, other])
        assert preview["status"] == "PREVIEW" and SHA(target) == before
        capture = work / "readback.img"
        installed = invoke([target, other], identity, apply=True, readback=capture)
        assert installed["status"] == "READBACK VERIFIED" and SHA(other) == sibling
        assert SHA(capture) == release["payloads"][release["disk"]]["sha256"]
        qemu = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
        def guest(disk, name):
            return RELEASE["ReleaseGuest"](qemu, kernel, disk, 0, output / (name + ".log"))
        with guest(capture, "installed") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("osstatus", "state=steady active=A active_seq=1")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.expect("appshell", "OurOS EL0 shell")
            g.expect("write /data/factory-test retained && echo saved", "^saved$")
            g.expect("exit", "App resources restored")
            g.poweroff()
        populated = SHA(capture)
        saved, reset = work / "backup.zip", work / "reset.img"
        report = RECOVERY["factory_reset"](capture, archive, manifest, signature, public, saved, reset, compiler)
        assert report["source_sha256"] == populated and SHA(capture) == populated and SHA(other) == sibling
        assert SHA(reset) == installed["image_sha256"]
        restored = work / "restored.img"
        runpy.run_path(str(ROOT / "scripts/backup-v7.py"))["restore"](saved, restored, compiler)
        assert SHA(restored) == populated
        with guest(restored, "restored") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("cat /data/factory-test", "^retained$")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.poweroff()
        with guest(reset, "factory-reset") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("ls /data/factory-test", "fs: path not found")
            g.expect("datacheck", "PASS: OurFS v7 inode reachability")
            g.poweroff()
    print("PASS: signed guided installation, target isolation, exact readback, factory reset and restored guest data.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    rehearsal(args.archive.resolve(), args.manifest.resolve(), args.host_compiler.resolve(), args.kernel.resolve(), args.output.resolve())


if __name__ == "__main__":
    main()
