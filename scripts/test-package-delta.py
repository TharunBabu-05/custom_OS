"""Package delta updates, conflicts and rollback (task 607).

A local signed repository on the boot volume holds deltademo 1 (full) and
deltademo 2, whose ELF and notes ship as deltas against version 1 in a v3
catalog. In QEMU the monitor installs 1, upgrades to 2 through the deltas
(the rebuilt ELF runs), refuses the delta on a system without its base,
refuses a dependency conflict, and rolls back to 1 atomically.
"""

import argparse
import json
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GUEST = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))["ReleaseGuest"]
FORMAT = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))["format_copy"]
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"


def boot_file(image, name):
    with image.open("rb") as media:
        return AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:]).contents(name)


def fixtures(work, image):
    executable = REPO["default_openssl"]()
    key = work / "fixture.key"
    subprocess.run([executable, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    hello = boot_file(image, b"HELLO   ELF")
    assert b"Hello from" in hello
    (work / "v1.elf").write_bytes(hello)
    (work / "v2.elf").write_bytes(hello.replace(b"Hello from", b"HELLO from"))
    notes = "".join(f"line {i:04d} of the release notes for deltademo\n" for i in range(160))
    (work / "v1.txt").write_text(notes, encoding="ascii")
    (work / "v2.txt").write_text(notes.replace("line 0100", "LINE 0100 changed in version 2"), encoding="ascii")

    def release(version, files, requires=()):
        return {"name": "deltademo", "version": version, "arch": "aarch64", "files": files,
                "requires": [{"name": n, "version": v} for n, v in requires]}

    def lib(name, version, *requires):
        (work / f"{name}{version}.txt").write_text(f"{name} {version}\n", encoding="ascii")
        return {"name": name, "version": version, "arch": "aarch64", "files": {"data.txt": f"{name}{version}.txt"},
                "requires": [{"name": n, "version": v} for n, v in requires]}

    manifests = {
        "V1": [release("1", {"main.elf": "v1.elf", "notes.txt": "v1.txt"})],
        "V2": [release("2", {"main.elf": {"source": "v2.elf", "delta_from": "v1.elf"},
                             "notes.txt": {"source": "v2.txt", "delta_from": "v1.txt"}})],
        "FULL2": [release("2", {"main.elf": "v2.elf", "notes.txt": "v2.txt"})],
        # alpha needs shared 1 and beta needs shared 2: both cannot be active.
        "CLASH": [lib("shared", "1"), lib("shared", "2"), lib("alpha", "1", ("shared", "1")),
                  lib("beta", "1", ("shared", "2"))],
    }
    out = {}
    for name, packages in manifests.items():
        manifest = work / f"{name}.json"
        manifest.write_text(json.dumps({"packages": packages}), encoding="ascii")
        out[name], pin = REPO["build"](manifest, key, executable, force_v2=True)
    assert out["V2"][:8] == b"OUROSRP3" and out["V1"][:8] == b"OUROSRP2"
    return out, pin


def prepare(image, disk, repositories):
    FORMAT(image, disk, 64)
    with disk.open("r+b") as media:
        fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
        for name, payload in repositories.items():
            if name != "FULL2":
                fat.add_file(f"{name:<8}OPR".encode("ascii"), payload)


def run(image, output):
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        work = Path(temporary)
        repositories, pin = fixtures(work, image)
        fresh, disk = work / "fresh.img", work / "delta.img"
        prepare(image, disk, repositories)
        prepare(image, fresh, repositories)
        with GUEST(QEMU, KERNEL, fresh, 0, output / "delta-fresh.log") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect(f"pkgtrust {pin}", "Package signing key pinned")
            g.expect("pkginstall /boot/V2.OPR deltademo 2", "Package delta base missing for deltademo")
            g.wait("Package operation failed")
            g.poweroff()
        with GUEST(QEMU, KERNEL, disk, 0, output / "delta.log") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect(f"pkgtrust {pin}", "Package signing key pinned")
            g.expect("pkginstall /boot/V1.OPR deltademo 1", "Package ready deltademo 1")
            g.expect("pkgstart deltademo", "Hello from an OurOS EL0 application.", 30)
            g.wait("App resources restored", 30)
            g.expect("pkginstall /boot/V2.OPR deltademo 2", "Package ready deltademo 2")
            g.expect("pkgverify deltademo", "Package verification passed")
            g.expect("pkgstart deltademo", "HELLO from an OurOS EL0 application.", 30)
            g.wait("App resources restored", 30)
            g.expect("pkginstall /boot/CLASH.OPR alpha 1", "Package ready alpha 1")
            g.expect("pkginstall /boot/CLASH.OPR beta 1", "Package operation failed")
            g.expect("pkgrollback deltademo", "Package rolled back deltademo")
            g.expect("pkgverify deltademo", "Package verification passed")
            g.expect("pkgstart deltademo", "Hello from an OurOS EL0 application.", 30)
            g.wait("App resources restored", 30)
            g.poweroff()
    v2, full = len(repositories["V2"]), len(repositories["FULL2"])
    print(f"PASS: deltademo 1 installed, upgraded to 2 through deltas (catalog {v2} bytes instead of {full}) and ran, "
          f"the delta was refused without its base, a dependency conflict was refused, and rollback restored 1.",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", type=Path, default=ROOT / "build/ci-fixture/work.img")
    parser.add_argument("--output", type=Path, default=ROOT / "build/package-delta")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    run(args.image.resolve(), output)


if __name__ == "__main__":
    main()
