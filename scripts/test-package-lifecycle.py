"""Verify signed dependency resolution, crash-atomic updates and rescue operation."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[1]
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
NAMES = ("base", "left", "right", "suite")


def bundles(work):
    executable = REPO["default_openssl"]()
    key = work / "fixture.key"
    subprocess.run([executable, "ecparam", "-name", "prime256v1", "-genkey",
                    "-noout", "-out", key], check=True)
    manifest = work / "repo.json"

    def release(name, version, *deps, arch="aarch64"):
        member = work / f"{name}-{version}.txt"
        member.write_text(f"{name} {version}\n", encoding="ascii")
        return {"name": name, "version": version, "arch": arch,
                "files": {"version.txt": member.name},
                "requires": [{"name": dep, "version": rev} for dep, rev in deps]}

    def diamond(version):
        return [release("suite", version, ("left", version), ("right", version)),
                release("right", version, ("base", version)),
                release("left", version, ("base", version)),
                release("base", version)]

    old, new = diamond("1"), diamond("2")
    conflict = diamond("2")
    conflict[1]["requires"][0]["version"] = "1"
    cycle = diamond("2")
    cycle[3]["requires"] = [{"name": "suite", "version": "2"}]
    foreign = diamond("2")
    foreign[3]["arch"] = "riscv64"
    fixtures = {}
    for name, graph in (("OLD", old), ("NEW", new), ("CLASH", conflict + old),
                        ("CYCLE", cycle), ("FOREIGN", foreign), ("MISSING", new[:-1])):
        manifest.write_text(json.dumps({"packages": graph}), encoding="ascii")
        fixtures[name], pin = REPO["build"](manifest, key, executable, force_v2=True)
    return fixtures, pin


def prepare(archive, disk, fixtures):
    with ZipFile(archive) as source:
        image, = [item for item in source.namelist() if item.endswith(".img")]
        with source.open(image) as reader, disk.open("wb") as writer:
            shutil.copyfileobj(reader, writer, 1024 * 1024)
    with disk.open("r+b") as media:
        fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
        for name, payload in fixtures.items():
            fat.add_file(f"{name:<8}OPR".encode("ascii"), payload)
        fat.add_file(b"TREE    CFG",
                     b"-n child -d parent -r 1 /boot/CORECHK.ELF service-crash\r\n"
                     b"-n parent /boot/IPCECHO.ELF serve parent\r\n"
                     b"-n side /boot/IPCECHO.ELF serve side\r\n")
        fat.add_file(b"LOOP    CFG",
                     b"-n first -d second /boot/DOZER.ELF\n"
                     b"-n second -d first /boot/DOZER.ELF\n")


def guest(kernel, disk, logs, name, *, rescue=False):
    mode = "rescue" if rescue else "monitor"
    return RELEASE["ReleaseGuest"](QEMU, kernel, disk, 0, logs / f"{name}.log",
                                    append=f"ouros.startup={mode} ouros.bootslot=auto",
                                    serial_socket=True)


def active(guest, version, pin, catalog):
    guest.send("pkginfo")
    remaining = set(NAMES)
    for _ in NAMES:
        row = guest.wait(r"^Package (\w+) (\d+) signer=([0-9a-f]+) catalog_sha256=([0-9a-f]+)$")
        name, actual, signer, digest = row.groups()
        assert name in remaining and actual == version and signer == pin and digest == catalog, row.string
        remaining.remove(name)
    guest.expect("pkgverify", "Package verification passed")
    guest.expect("cat /data/lifecycle.cfg", "^retained-config")


def service_tree(guest):
    guest.expect("svc boot /boot/LOOP.CFG", "^Service tree refused")
    guest.expect("svc list", "No configured services")
    guest.send("svc boot /boot/TREE.CFG")
    guest.wait("^Service booted parent$")
    guest.wait("^Service booted child$")
    guest.wait("^Service booted side$")
    guest.wait("^Service tree started")
    # A supervised process registers its listener on its first scheduler slice.
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        row = guest.expect("appexec /boot/IPCECHO.ELF call side before-budget",
                           r"^(IPC echo matched: before-budget|ipcecho: connection failed)$")
        guest.wait("App resources restored")
        if row.group().startswith("IPC echo matched"):
            break
        time.sleep(0.05)
    else:
        raise AssertionError("Unrelated service did not register its listener")
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        row = guest.expect("svc status child", r"^Service name=child .*retry_budget=1 retries_left=\d")
        if re.search(r"enabled=no active=no launches=2 restarts=1 .*retries_left=0$", row.string):
            break
        time.sleep(0.25)
    else:
        raise AssertionError("Child did not exhaust its one-restart budget")
    guest.monitor_app("appexec /boot/IPCECHO.ELF call side after-budget", "IPC echo matched: after-budget")
    guest.expect("svc stop parent", r"Service name=parent .*enabled=no")
    guest.expect("svc stop side", r"Service name=side .*enabled=no")


def verify(archive, kernel, logs, work):
    fixtures, pin = bundles(work)
    hashes = {name: hashlib.sha256(payload).hexdigest() for name, payload in fixtures.items()}
    disk = work / "lifecycle.img"
    prepare(archive, disk, fixtures)
    baseline = work / "baseline.img"
    with guest(kernel, disk, logs, "initial") as g:
        g.boot(data_expected="/data: OurFS v7")
        g.expect(f"pkgtrust {pin}", "Package signing key pinned")
        g.expect("pkgtrust save", "Package trust store saved")
        g.send("write /data/lifecycle.cfg retained-config")
        g.expect("pkgimport /boot/OLD.OPR suite 1", "Offline bundle imported")
        g.expect("pkginstall @catalog suite 1", "Package ready suite 1")
        active(g, "1", pin, hashes["OLD"])
        g.send("pkgplan /boot/NEW.OPR suite 2")
        for name in NAMES:
            g.wait(f"^stage {name} 2$")
        g.wait("Package plan verified")
        for invalid in ("CLASH", "CYCLE", "FOREIGN", "MISSING"):
            g.expect(f"pkginstall /boot/{invalid}.OPR suite 2", "Package operation failed")
        g.expect("pkgimport /boot/MISSING.OPR suite 2", "Package operation failed")
        g.expect("pkgplan @catalog suite 1", "Package plan verified")
        active(g, "1", pin, hashes["OLD"])
        g.expect("osverify", "OS kernel verification passed", 90)
        g.wait("Package verification passed")
        service_tree(g)
        g.poweroff()
    shutil.copyfile(disk, baseline)
    for boundary in (1, 2, 3):
        if boundary > 1:
            shutil.copyfile(baseline, disk)
        with guest(kernel, disk, logs, f"cut-{boundary}") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect(f"pkginstallcut {boundary} /boot/NEW.OPR suite 2", f"^Package cut point {boundary}$")
            g.process.kill()
            g.process.wait(timeout=15)
        version = "2" if boundary == 3 else "1"
        with guest(kernel, disk, logs, f"reopen-{boundary}") as g:
            g.boot(data_expected="/data: OurFS v7", enable_v7=False)
            active(g, version, pin, hashes["NEW" if boundary == 3 else "OLD"])
            g.poweroff()
    shutil.copyfile(baseline, disk)
    with guest(kernel, disk, logs, "rescue", rescue=True) as g:
        g.boot(data_expected="/data: OurFS v7", enable_v7=False)
        g.expect("rescue pkginstall /boot/MISSING.OPR suite 2", "Package operation failed")
        active(g, "1", pin, hashes["OLD"])
        g.expect("rescue pkginstall /boot/NEW.OPR suite 2", "Package ready suite 2")
        g.wait("/data: OurFS v7 read-only")
        g.expect("datawrite on", "unsupported filesystem format")
        active(g, "2", pin, hashes["NEW"])
        g.poweroff()
    with disk.open("r+b") as media:
        fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
        cluster, _ = fat.find(b"OUROS   IMG")
        media.seek(fat.cluster(cluster)*512)
        media.write(b"BAD!")
    with guest(kernel, disk, logs, "mismatch", rescue=True) as g:
        g.boot(data_expected="/data: OurFS v7", enable_v7=False)
        g.expect("osverify", r"^/OUROS\.IMG sha256=[0-9a-f]{64} MISMATCH$", 90)
        g.wait("OS verification unavailable or failed")
        g.wait("Package verification passed")
        g.poweroff()
    print("PASS: diamond order, refusal, three power cuts, retained configuration, offline rescue, "
          "service budget and installed provenance.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/handoff-test/kernel.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "build/package-lifecycle")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        verify(args.archive.resolve(), args.kernel.resolve(), args.output.resolve(), Path(directory).resolve())


if __name__ == "__main__":
    main()
