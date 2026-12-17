"""Rehearse logical restore, rescue and signed schema migrations on QEMU disks."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tempfile
import time
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[1]
TOOLS = runpy.run_path(str(ROOT / "scripts/recover-pi5.py"))
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
WORKLOAD = runpy.run_path(str(ROOT / "scripts/test-v7-workload.py"))
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
AB = TOOLS["AB"]
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
MONITOR = "ouros.startup=monitor ouros.bootslot=auto"
RESCUE = "ouros.startup=rescue ouros.bootslot=auto ouros.trialhealth=auto"
HEALTH = MONITOR + " ouros.trialhealth=auto"
PASSWORD = "Recovery-test-123"


def guest(kernel, disk, output, name, args=MONITOR):
    return RELEASE["ReleaseGuest"](QEMU, kernel, disk, 0, output / f"{name}.log", append=args)


def write_fixture(image, index, entries):
    with image.open("r+b") as media:
        where = AB["partition"](AB["read"](media, 0), index)
        fat = AB["Fat"](media, *where[1:])
        for name, payload in entries.items():
            fat.add_file(name, payload)


def digest_image(image):
    with image.open("rb") as stream:
        return TOOLS["sha"](stream)


def incompatible_state_copy(base, work):
    media = work / "state-conflict.img"
    shutil.copyfile(base, media)
    with media.open("r+b") as disk:
        exchange = AB["partition"](AB["read"](disk, 0), 2)[1]
        sector = AB["read"](disk, exchange+2)
        struct.pack_into("<I", sector, 44, 1)
        sector[480:] = hashlib.sha256(sector[:480]).digest()
        AB["write"](disk, exchange+2, sector)
    before = digest_image(media)
    try:
        TOOLS["inventory"](media)
    except ValueError as error:
        assert "conflicting slot state" in str(error)
    else:
        raise AssertionError("inventory accepted conflicting same-generation slot state")
    assert digest_image(media) == before
    media.unlink()


def corrupt_file(image, index, name):
    with image.open("r+b") as media:
        fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), index)[1:])
        cluster, _ = fat.find(name)
        media.seek(fat.cluster(cluster)*512)
        media.write(b"BAD!")


def installer_fixtures(work):
    openssl = REPO["default_openssl"]()
    key = work / "fixture-key.pem"
    subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-out", key], check=True, capture_output=True)
    descriptor = work / "migration"
    bundles = {}
    for file, mode in ((b"ADDITIVEORB", b"A"), (b"DEFERREDORB", b"C"), (b"BADMODE ORB", b"X")):
        descriptor.write_bytes(b"OUROSMG1" + mode)
        bundles[file], pin = REPO["build_release"]([f"MIGRATE.BIN={descriptor}"], 2, "aarch64", key, openssl)
    for file, features in ((b"ADDITIVEORB", 15), (b"DEFERREDORB", 15), (b"BADFS   ORB", 1)):
        contract = work / "data-contract"
        contract.write_bytes(struct.pack("<8sII", b"OUROSDF1", 7, features))
        entries = [f"DATAFMT.BIN={contract}"]
        if file != b"BADFS   ORB":
            descriptor.write_bytes(b"OUROSMG1" + (b"A" if file == b"ADDITIVEORB" else b"C"))
            entries.append(f"MIGRATE.BIN={descriptor}")
        bundles[file], pin = REPO["build_release"](entries, 2, "aarch64", key, openssl)
    tampered = bytearray(bundles[b"ADDITIVEORB"])
    tampered[-1] ^= 1
    bundles[b"TAMPER  ORB"] = tampered
    manifest = work / "catalog.json"
    manifest.write_text(json.dumps({"packages": [{"name": "restoreapp", "arch": "aarch64", "version": "1",
        "files": {"main.elf": str(ROOT / "build/apps/HELLO.ELF")}}]}), encoding="utf-8")
    bundles[b"RESTORE OPR"], app_pin = REPO["build"](manifest, key, openssl, force_v2=True)
    assert app_pin == pin
    return bundles, pin


def stage(kernel, media, output, pin, release, name):
    with guest(kernel, media, output, name) as g:
        g.boot(data_expected="/data: OurFS v7")
        g.expect("cat /data/app.conf", "^legacy$")
        g.enable_exchange()
        g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
        g.expect("osupgrade boot /exchange/TAMPER.ORB", "OS installer failed: file access mode denied")
        g.expect("osupgrade boot /exchange/BADMODE.ORB", "OS installer failed: unsupported")
        g.expect("osupgrade boot /exchange/BADFS.ORB", "OS installer failed: unsupported")
        g.expect("osstatus", "state=steady active=A active_seq=1")
        g.expect("cat /data/app.conf", "^legacy$")
        g.expect(f"osupgrade boot /exchange/{release}.ORB", "pending=B attempts=1", 90)
        g.poweroff()
    observed = TOOLS["inventory"](media)["installer"]
    assert observed["pending_slot"] == 4 and observed["pending_sequence"] == 2


def migration(kernel, base, output, work, pin):
    for mode in ("ADDITIVE", "REJECT", "DEFERRED"):
        media = work / f"{mode}.img"
        shutil.copyfile(base, media)
        stage(kernel, media, output, pin, "DEFERRED" if mode != "ADDITIVE" else mode, mode+"-stage")
        if mode == "REJECT":
            corrupt_file(media, 3, b"HELLO   ELF")
            with guest(kernel, media, output, "unhealthy-trial", HEALTH) as g:
                g.wait("Trial health: shell failed.", 60)
                g.wait("Trial health: known-good slot retained.")
                g.wait("Reboot: storage synchronized")
                g.wait("OurOS: AArch64 kernel booted")
                g.boot(data_expected="/data: OurFS v7", enable_v7=False)
                g.expect("osstatus", "state=recovered active=A active_seq=1")
                g.expect("cat /data/app.conf", "^legacy$")
                g.expect("stat /data/app-v2.conf", "fs: path not found")
                g.poweroff()
        else:
            with guest(kernel, media, output, mode+"-trial") as g:
                g.boot(data_expected="/data: OurFS v7", enable_v7=False)
                g.expect("osstatus", "pending=B attempts=0")
                g.expect("cat /data/app.conf", "^legacy$")
                if mode == "ADDITIVE":
                    g.expect("cat /data/app-v2.conf", "^OUROS-CONFIG-2$")
                    g.wait("^legacy$")
                    g.expect("oscommit boot", "state=steady active=B active_seq=2", 90)
                    g.poweroff()
                else:
                    g.expect("stat /data/app-v2.conf", "fs: path not found")
                    g.expect("oscommit boot cut 2", "OS installer failed: storage I/O error")
                    g.expect("osstatus", "state=committing active=A")
                    g.process.kill()
            for run in (1, 2):
                with guest(kernel, media, output, f"{mode}-reopen-{run}") as g:
                    g.boot(data_expected="/data: OurFS v7", enable_v7=False)
                    g.expect("osstatus", "state=steady active=B active_seq=2")
                    g.expect("cat /data/app-v2.conf", "^OUROS-CONFIG-2$")
                    g.wait("^legacy$")
                    g.expect("cat /data/app.conf", "^legacy$")
                    g.expect("datacheck", "PASS: OurFS v7 inode reachability")
                    g.poweroff()
        media.unlink()
    print("PASS: signed additive migration, unhealthy deferred trial rollback, and deferred commit interruption recovery.")


def rescue(kernel, base, output, work, pin):
    media = work / "rescue.img"
    shutil.copyfile(base, media)
    stage(kernel, media, output, pin, "DEFERRED", "rescue-stage")
    corrupt_file(media, 3, b"SHELL   ELF")
    first, _ = TOOLS["geometry"](media)
    with media.open("r+b") as disk:
        AB["write"](disk, first+8, b"X"*512)
    before = digest_image(media)
    journal_digest = hashlib.sha256(b"X"*512).hexdigest()
    with guest(kernel, media, output, "rescue-read-only", RESCUE) as g:
        g.wait("OurOS rescue monitor: boot disk read-only")
        g.booting = False
        g.wait("Kernel monitor ready")
        g.expect("storageinit", "/boot: FAT32 read-only")
        g.expect("osstatus", "pending=B attempts=1")
        g.expect("datainit", "Data mount failed: corrupt filesystem")
        g.expect(f"rescue export {first+8}", f"RESCUE-SHA256 {journal_digest}")
        g.expect("datarepair", "Rescue repair requires 'rescue repair'")
        g.poweroff()
    assert digest_image(media) == before
    with guest(kernel, media, output, "rescue-explicit-repair", RESCUE) as g:
        g.wait("Kernel monitor ready")
        g.expect("storageinit", "/boot: FAT32 read-only")
        g.expect("rescue repair", r"journal_cleared=1", 90)
        g.expect("datainit", "/data: OurFS v7 read-only")
        g.expect("datacheck", "PASS: OurFS v7 inode reachability")
        g.expect("datawrite on", "unsupported filesystem format")
        g.expect("osstatus", "pending=B attempts=1")
        g.poweroff()
    media.unlink()
    print("PASS: damaged shell, corrupt journal and pending trial reached read-only rescue. Explicit repair succeeded.")


def install_backup(kernel, standard, output, work, compiler, fixtures, pin):
    original = work / "source.img"
    layout = work / "source-layout.img"
    restored = work / "restored.img"
    FORMAT = TOOLS["FORMAT"]
    FORMAT["format_copy"](standard, layout, 32, data_mib=16, path_cow=True, large_index=True)
    AB["generate"](layout, original, acceptance=True)
    write_fixture(original, 2, {b"RESTORE OPR": fixtures[b"RESTORE OPR"]})
    with guest(kernel, original, output, "backup-source") as g:
        g.boot(data_expected="/data: OurFS v7")
        g.send("accountadd restoreuser 1001 1002 15")
        time.sleep(0.4)
        g.send(PASSWORD)
        time.sleep(0.4)
        g.expect(PASSWORD, "Account added.")
        g.enable_exchange()
        g.expect(f"pkgtrust {pin}", "Package signing key pinned.")
        g.expect("pkgtrust save", "Package trust store saved.")
        g.expect("pkginstall /exchange/RESTORE.OPR restoreapp 1", "Package ready restoreapp 1")
        g.expect("appshell", "OurOS EL0 shell")
        g.expect("write /data/config.txt restore-config && echo config-ready", "^config-ready$")
        g.app("run -t 90 /boot/FSCHK.ELF v7-stream", "PASS: bounded writes and a 128 MiB sparse file", timeout=100)
        g.expect("exit", "App resources restored")
        g.monitor_app("appexec /boot/OSCTL.ELF chown 1001 1002 /data/config.txt")
        g.monitor_app("appexec /boot/OSCTL.ELF chmod 640 /data/config.txt")
        g.poweroff()
    source_before = digest_image(original)
    archive = output / "recovery-files.zip"
    TOOLS["backup"](original, archive, compiler)
    assert digest_image(original) == source_before
    rejected = work / "bad-backup.zip"
    with ZipFile(archive) as good, ZipFile(rejected, "x") as bad:
        bad.writestr("manifest.json", good.read("manifest.json"))
        bad.writestr("files.v7", b"X" * good.getinfo("files.v7").file_size)
    refused = work / "refused.img"
    try:
        TOOLS["restore"](rejected, original, refused, compiler)
    except ValueError as error:
        assert "digest differs" in str(error)
    else:
        raise AssertionError("restore accepted damaged archive records")
    assert not refused.exists() and digest_image(original) == source_before
    start = time.monotonic()
    manifest = TOOLS["rebuild"](archive, standard, restored, compiler, 24)
    host_seconds = time.monotonic()-start
    assert TOOLS["geometry"](original)[1] != TOOLS["geometry"](restored)[1]
    WORKLOAD["fsck"](restored, compiler)
    with guest(kernel, restored, output, "backup-restored") as g:
        g.boot(data_expected="/data: OurFS v7", enable_v7=False)
        g.expect("osstatus", "state=steady active=A active_seq=1")
        g.expect("datacheck", "PASS: OurFS v7 inode reachability")
        g.expect("stat /data/stream", "bytes=134217728")
        g.expect("pkgtrust list", pin)
        g.expect("pkgstart restoreapp", "Hello from an OurOS EL0 application.")
        g.wait("App resources restored")
        g.send("appterm 30 /boot/LOGIN.ELF restoreuser")
        g.wait("session_seconds=30")
        time.sleep(0.6)
        g.expect(PASSWORD, "Authenticated session.")
        g.wait("OurOS EL0 shell")
        g.expect("run /boot/LOGIN.ELF", "uid=1001 gid=1002")
        g.wait("child exit=0")
        g.expect("cat /data/config.txt", "^restore-config$")
        expected = hashlib.sha256(b"restore-config").hexdigest()
        g.expect(f"sha256 /data/config.txt {expected}", rf"^{expected}  /data/config.txt$")
        g.expect("exit", "App resources restored")
        g.poweroff()
    report = {"host_rebuild_seconds": round(host_seconds, 2),
              "rebuild_through_guest_verification_seconds": round(time.monotonic()-start, 2),
              "archive_records_sha256": manifest["records_sha256"], "config_sha256": expected,
              "limitations": manifest["limitations"]}
    (output / "recovery-report.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    print("PASS: rebuilt A/B disk, restored accounts, signed app, ownership and sparse indexed file.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("standard", type=Path, help="A standard two-partition Pi image")
    parser.add_argument("--host-compiler", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--only", choices=("all", "migration", "rescue", "rebuild"), default="all")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(dir=args.output) as scratch:
        work = Path(scratch)
        fixtures, pin = installer_fixtures(work)
        if args.only in ("all", "migration", "rescue"):
            layout = work / "base.img"
            base = work / "base-ab.img"
            TOOLS["FORMAT"]["format_copy"](args.standard, layout, 32)
            AB["generate"](layout, base, acceptance=True)
            write_fixture(base, 2, fixtures)
            before = digest_image(base)
            assert TOOLS["inventory"](base)["installer"]["active_sequence"] == 1
            assert digest_image(base) == before
            incompatible_state_copy(base, work)
            with guest(args.kernel, base, args.output, "schema-source") as g:
                g.boot(data_expected="/data: OurFS v7")
                g.expect("appshell", "OurOS EL0 shell")
                g.expect("write /data/app.conf legacy && echo config-ready", "^config-ready$")
                g.expect("cat /data/app.conf", "^legacy$")
                g.expect("exit", "App resources restored")
                g.monitor_app("appexec /boot/OSCTL.ELF chmod 644 /data/app.conf")
                g.poweroff()
            if args.only in ("all", "migration"):
                migration(args.kernel, base, args.output, work, pin)
            if args.only in ("all", "rescue"):
                rescue(args.kernel, base, args.output, work, pin)
        if args.only in ("all", "rebuild"):
            install_backup(args.kernel, args.standard, args.output, work, args.host_compiler, fixtures, pin)


if __name__ == "__main__":
    main()
