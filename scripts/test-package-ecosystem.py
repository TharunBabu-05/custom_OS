"""Verify SDK capability queries, compat.txt checks, upgrade previews, config diffs, and rollback-safe cleanup."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
V7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
RELEASE = runpy.run_path(str(ROOT / "scripts/test-release-qemu.py"))
QEMU = ROOT / ".dist/qemu/qemu-system-aarch64.exe"
KERNEL = ROOT / "build/handoff-test/kernel.bin"
DEFAULT_ARM_GCC = next(ROOT.glob(".dist/arm-gnu-toolchain*/bin/aarch64-none-elf-gcc.exe"))

PROBE_C = r'''
#include "user.h"
#include "libc.h"
#include "sdk_caps.h"

int app_main(void)
{
    struct sdk_abi_info info;
    if (!uos_abi_query(&info)) {
        uos_puts("abiprobe: fallback\n");
        return 1;
    }
    printf("abiprobe: sdk=%u abi=%u arch=%s\n",
           info.sdk_version, info.syscall_abi, package_arch_name(info.arch));
    printf("abiprobe: features=%s\n", info.features);
    char reason[SDK_REASON_MAX];
    const char *good = "sdk=1\nabi=1\nabi_minor=1\narch=aarch64\nrequires=gui,canvas,v7\n";
    if (!sdk_compat_check(good, strlen(good), &info, reason)) {
        printf("abiprobe: unexpected failure %s\n", reason);
        return 2;
    }
    const char *bad = "requires=gui,vulkan\n";
    if (sdk_compat_check(bad, strlen(bad), &info, reason)) {
        uos_puts("abiprobe: accepted missing capability\n");
        return 3;
    }
    printf("abiprobe: rejected=%s\n", reason);
    const char *future = "abi=1\nabi_minor=4294967295\n";
    if (sdk_compat_check(future, strlen(future), &info, reason)) { return 4; }
    return 0;
}
'''


def build_fixtures(sdk_dir, arm_gcc, work):
    openssl = REPO["default_openssl"]()
    key = work / "pkg.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", str(key)], check=True)

    def compile_app(name, code, compat=None):
        src = work / f"{name}.c"
        elf = work / f"{name}.elf"
        src.write_text(code, encoding="ascii")
        cmd = [sys.executable, str(sdk_dir / "build.py"), "--target", "aarch64", "--cc", str(arm_gcc)]
        if compat:
            cp = work / f"{name}-compat.txt"
            cp.write_text(compat, encoding="ascii")
            cmd += ["--check-compat", str(cp)]
        cmd += ["-o", str(elf), str(src)]
        subprocess.run(cmd, check=True)
        return elf

    def app_src(tag):
        return f'#include "user.h"\nint app_main(void) {{ uos_puts("{tag}\\n"); return 0; }}\n'

    probe = compile_app("abiprobe", PROBE_C)
    v1_elf = compile_app("cfgv1", app_src("cfgapp-v1"), "sdk=1\nabi=1\narch=aarch64\nrequires=v7\n")
    v2_elf = compile_app("cfgv2", app_src("cfgapp-v2"), "sdk=1\nabi=1\narch=aarch64\nrequires=v7\n")
    v3_elf = compile_app("cfgv3", app_src("cfgapp-v3"), "sdk=1\nabi=1\narch=aarch64\nrequires=v7\n")
    side_elf = compile_app("side", app_src("side-v1"))

    # Verify build.py --check-compat rejects missing capability at build time.
    bad_cp = work / "bad-build-compat.txt"
    bad_cp.write_text("requires=vulkan\n", encoding="ascii")
    res = subprocess.run(
        [sys.executable, str(sdk_dir / "build.py"), "--target", "aarch64", "--cc", str(arm_gcc),
         "--check-compat", str(bad_cp), "-o", str(work / "unused.elf"), str(work / "side.c")],
        capture_output=True, text=True,
    )
    if res.returncode == 0 or "missing capability vulkan" not in res.stderr:
        raise RuntimeError(f"build.py --check-compat did not reject vulkan: {res.returncode} {res.stderr!r}")

    def make_repo(out_name, packages):
        manifest = work / f"{out_name}.json"
        manifest.write_text(json.dumps({"packages": packages}), encoding="ascii")
        blob, pin = REPO["build"](manifest, key, openssl, force_v2=True)
        target = work / f"{out_name}.OPR"
        target.write_bytes(blob)
        return target, pin

    def write_text(name, content):
        p = work / name
        p.write_text(content, encoding="ascii")
        return str(p)

    good_compat = write_text("good.compat", "sdk=1\nabi=1\narch=aarch64\nrequires=v7\n")
    repos = {}
    pin = None
    specs = {
        "BADSDK": [{"name": "bad", "version": "1", "arch": "aarch64",
                    "files": {"main.elf": str(side_elf), "compat.txt": write_text("badsdk.txt", "sdk=2\n")}}],
        "BADABI": [{"name": "bad", "version": "1", "arch": "aarch64",
                    "files": {"main.elf": str(side_elf), "compat.txt": write_text("badabi.txt", "abi=2\n")}}],
        "BADARCH": [{"name": "bad", "version": "1", "arch": "aarch64",
                     "files": {"main.elf": str(side_elf), "compat.txt": write_text("badarch.txt", "arch=riscv64\n")}}],
        "BADFEAT": [{"name": "bad", "version": "1", "arch": "aarch64",
                     "files": {"main.elf": str(side_elf), "compat.txt": write_text("badfeat.txt", "requires=gui,vulkan\n")}}],
        "BADFMT": [{"name": "bad", "version": "1", "arch": "aarch64",
                    "files": {"main.elf": str(side_elf), "compat.txt": write_text("badfmt.txt", "bogus=1\n")}}],
        "CFG1": [{"name": "cfgapp", "version": "1", "arch": "aarch64",
                  "files": {"main.elf": str(v1_elf), "compat.txt": good_compat,
                            "config.txt": write_text("cfg1.txt", "mode=safe\nworkers=2\n")}}],
        "CFG2": [{"name": "cfgapp", "version": "2", "arch": "aarch64",
                  "files": {"main.elf": str(v2_elf), "compat.txt": good_compat,
                            "config.txt": write_text("cfg2.txt", "mode=fast\nworkers=2\n")}}],
        "CFG2ALT": [{"name": "cfgapp", "version": "2", "arch": "aarch64",
                     "files": {"main.elf": str(v2_elf), "compat.txt": good_compat,
                               "config.txt": write_text("cfg2alt.txt", "mode=turbo\nworkers=4\n")}}],
        "CFG3": [{"name": "cfgapp", "version": "3", "arch": "aarch64",
                  "files": {"main.elf": str(v3_elf), "compat.txt": good_compat,
                            "config.txt": write_text("cfg3.txt", "mode=v3\nworkers=2\n")}}],
        "SIDE1": [{"name": "side", "version": "1", "arch": "aarch64", "files": {"main.elf": str(side_elf)}}],
        "SIDE2": [{"name": "side", "version": "2", "arch": "aarch64", "files": {"main.elf": str(side_elf)}}],
    }
    for name, pkgs in specs.items():
        repos[name], pin = make_repo(name, pkgs)
    return probe, repos, pin


def add_boot_files(disk, probe, repos):
    with disk.open("r+b") as media:
        fat = AB["Fat"](media, *AB["partition"](AB["read"](media, 0), 0)[1:])
        fat.add_file(b"ABIPROBEELF", probe.read_bytes())
        for name, path in repos.items():
            fat.add_file(f"{name:<8}OPR".encode("ascii"), path.read_bytes())


def sha256_file(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verify(image, sdk_zip, arm_gcc, output):
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        sdk_dir = work / "sdk"
        with ZipFile(sdk_zip) as archive:
            archive.extractall(sdk_dir)
        probe, repos, pin = build_fixtures(sdk_dir, arm_gcc, work)
        disk = work / "ecosystem.img"
        V7["format_copy"](image, disk, 32, path_cow=True, large_index=True)
        add_boot_files(disk, probe, repos)

        def guest(name):
            return RELEASE["ReleaseGuest"](QEMU, KERNEL, disk, 0, output / f"{name}.log",
                                           append="ouros.startup=monitor", serial_socket=True)

        # Phase 1: install v1, run read-only preview checks after reopening read-only.
        with guest("compat-and-v1") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.expect("appexec /boot/ABIPROBE.ELF", r"^abiprobe: sdk=1 abi=1 arch=aarch64$")
            g.wait(r"^abiprobe: features=.*\bv7\b")
            g.wait(r"^abiprobe: rejected=missing capability vulkan$")
            g.expect(f"pkgtrust {pin}", "Package signing key pinned")
            g.expect("pkgtrust save", "Package trust store saved")
            for repo_name, expected in (
                ("BADSDK", "requires sdk=2 (supported <=1)"),
                ("BADABI", "requires abi=2 (supported <=1)"),
                ("BADARCH", "requires arch=riscv64 (host aarch64)"),
                ("BADFEAT", "missing capability vulkan"),
                ("BADFMT", "invalid compat.txt"),
            ):
                g.expect(f"pkgplan /boot/{repo_name}.OPR bad 1", re.escape(expected))
                g.expect(f"pkginstall /boot/{repo_name}.OPR bad 1", re.escape(expected))
            g.expect("pkginstall /boot/CFG1.OPR cfgapp 1", "Package ready cfgapp 1")
            g.expect("pkgstart cfgapp", "^cfgapp-v1$")
            g.expect("pkginstall /boot/SIDE1.OPR side 1", "Package ready side 1")
            g.poweroff()

        # Phase 2: prove pkgplan touches zero bytes on disk (runs with /data read-only!).
        before_ro = sha256_file(disk)
        with guest("readonly-plan") as g:
            g.boot(data_expected="/data: OurFS v7", enable_v7=False)
            g.send("pkgplan /boot/CFG2.OPR cfgapp 2")
            plan_id = g.wait(r"^plan_id=([0-9a-f]{16})$").group(1)
            g.wait("^stage cfgapp 2$")
            g.wait(r"^detail cfgapp was=1 slot=2 bytes=\d+ delta=")
            g.wait(r"^config cfgapp config\.txt: modified")
            g.wait(r"^- mode=safe$")
            g.wait(r"^\+ mode=fast$")
            g.wait(r"^space stage_bytes=\d+ delta_bytes=")
            g.wait("^Package plan verified.$")
            g.expect("pkglist", "^cfgapp 1$")
            g.poweroff()
        after_ro = sha256_file(disk)
        if before_ro != after_ro:
            raise RuntimeError("pkgplan modified disk state!")

        # Phase 3: matching preview, recalculation reasons, rollback-preserving cleanup, and cut recovery.
        with guest("plan-and-cleanup") as g:
            g.boot(data_expected="/data: OurFS v7")
            g.send("pkgplan /boot/CFG2.OPR cfgapp 2")
            matched_id = g.wait(r"^plan_id=([0-9a-f]{16})$").group(1)
            if matched_id != plan_id:
                raise RuntimeError(f"Preview plan_id changed across read-only reboot: {plan_id} vs {matched_id}")
            g.wait("^Package plan verified.$")
            g.send("pkginstall /boot/CFG2.OPR cfgapp 2")
            g.wait(f"^Plan matches preview {matched_id}.$")
            g.wait("^Package ready cfgapp 2$")
            g.expect("pkgstart cfgapp", "^cfgapp-v2$")

            # Mutate installed packages between preview and install.
            g.expect("pkgplan /boot/CFG3.OPR cfgapp 3", "^Package plan verified.$")
            g.expect("pkgremove side", "Package removed side")
            g.send("pkginstall /boot/CFG3.OPR cfgapp 3")
            g.wait(r"^Plan recalculated: installed packages changed \([0-9a-f]{16} -> [0-9a-f]{16}\)\.$")
            g.wait("^Package ready cfgapp 3$")

            # Change catalog between preview and install.
            g.expect("pkgplan /boot/CFG2.OPR cfgapp 2", "^Package plan verified.$")
            g.send("pkginstall /boot/CFG2ALT.OPR cfgapp 2")
            g.wait(r"^Plan recalculated: catalog changed \([0-9a-f]{16} -> [0-9a-f]{16}\)\.$")
            g.wait("^Package ready cfgapp 2$")

            # Reinstall side 1, then leave a partial staged payload via pkginstallcut 1 on side 2.
            g.expect("pkginstall /boot/SIDE1.OPR side 1", "Package ready side 1")
            g.expect("pkginstallcut 1 /boot/SIDE2.OPR side 2", "^Package cut point 1$")
            # Cleanup must reclaim side's incomplete payload while retaining cfgapp's valid v3 rollback.
            row = g.expect("pkgprune", r"^Package cleanup complete: bytes_reclaimed=(\d+) kept_rollback=(\d+) kept_busy=(\d+)$")
            reclaimed, kept_rb = int(row.group(1)), int(row.group(2))
            if reclaimed <= 0 or kept_rb < 1:
                raise RuntimeError(f"Unexpected cleanup result: {row.group(0)!r}")
            g.expect("pkgrollback cfgapp", "^Package rolled back cfgapp 3$")
            g.expect("pkgstart cfgapp", "^cfgapp-v3$")
            g.poweroff()

    print("PASS: /proc/abi query, compat.txt rejection, zero-write preview + config diff, "
          "plan match/recalculation reasons, and rollback-safe inactive payload cleanup.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--arm-gcc", type=Path, default=DEFAULT_ARM_GCC)
    parser.add_argument("--output", type=Path, default=ROOT / "build/package-ecosystem")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    verify(args.image.resolve(), args.sdk.resolve(), args.arm_gcc.resolve(), args.output.resolve())


if __name__ == "__main__":
    main()
