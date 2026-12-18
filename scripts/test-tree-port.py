"""Qualify the upstream tree 1.8.0 port across AArch64, RV64 and x86_64 against the host build."""
import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
TREE = runpy.run_path(str(ROOT / "scripts/sdk-tree.py"))
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
CROSS = SDK["ARCH"]
REPO = SDK["REPO"]
V7 = SDK["V7"]
V7_SCALE = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
AB = runpy.run_path(str(ROOT / "scripts/image-rpi5-ab.py"))
DEFAULT_ARM_GCC = next(ROOT.glob(".dist/arm-gnu-toolchain*/bin/aarch64-none-elf-gcc.exe"))
DEFAULT_CLANG = ROOT / ".dist/msys-clang/clang64/bin/clang.exe"

CASES = (
    ("depth1", ("--charset=ASCII", "--noreport", "-L", "1")),
    ("include", ("--charset=ASCII", "--noreport", "-P", "*.txt")),
    ("exclude", ("--charset=ASCII", "--noreport", "-I", "ignore*")),
    ("dirs", ("--charset=ASCII", "--noreport", "-d")),
    ("hidden", ("--charset=ASCII", "--noreport", "-a", "-L", "1")),
)


def make_fixture_tree(root):
    (root / "sub/deep").mkdir(parents=True)
    (root / "alpha.txt").write_text("a\n", encoding="ascii")
    (root / "ignore.log").write_text("b\n", encoding="ascii")
    (root / ".hidden").write_text("h\n", encoding="ascii")
    (root / "sub/beta.txt").write_text("c\n", encoding="ascii")
    (root / "sub/deep/gamma.txt").write_text("d\n", encoding="ascii")


def expected_outputs(host_exe, fixture_dir):
    results = {}
    for name, flags in CASES:
        raw = subprocess.check_output([str(host_exe), *flags, str(fixture_dir)], text=True)
        lines = [line.rstrip("\r") for line in raw.splitlines() if line.strip()]
        # Normalize root path line for comparison against /data/treetest.
        lines[0] = "/data/treetest"
        results[name] = lines
    return results


def build_signed_packages(work, outputs, pkg_dir):
    openssl = REPO["default_openssl"]()
    key = work / "tree.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", str(key)], check=True)
    pkg_dir.mkdir(parents=True, exist_ok=True)
    compat = work / "compat.txt"
    built = {}
    pin = None
    for arch in ("aarch64", "riscv64"):
        elf = outputs[arch]
        if elf.stat().st_size > 49152:
            raise RuntimeError(f"{arch} tree ELF exceeds OUROSRP2 49152-byte member limit: {elf.stat().st_size}")
        reqs = "posix,v7" if arch == "aarch64" else "native"
        compat.write_text(f"sdk=1\nabi=1\narch={arch}\nrequires={reqs}\n", encoding="ascii")
        manifest = work / f"tree-{arch}.json"
        manifest.write_text(json.dumps({"packages": [
            {"name": "tree", "version": TREE["VERSION"], "arch": arch,
             "files": {"main.elf": str(elf), "compat.txt": str(compat)}}
        ]}), encoding="ascii")
        blob, pin = REPO["build"](manifest, key, openssl, force_v2=True)
        dest = pkg_dir / f"tree-{arch}.opr"
        dest.write_bytes(blob)
        built[arch] = dest
    # Also build a single-member RV64 catalog for pkgapply.elf (which expects files==1).
    rv_manifest = work / "tree-rv64-apply.json"
    rv_manifest.write_text(json.dumps({"packages": [
        {"name": "tree", "version": TREE["VERSION"], "arch": "riscv64",
         "files": {"main.elf": str(outputs["riscv64"])}}
    ]}), encoding="ascii")
    rv_blob, _ = REPO["build"](rv_manifest, key, openssl, force_v2=True)
    rv_apply = work / "TREEAPP.OPR"
    rv_apply.write_bytes(rv_blob)
    trust = work / "PIN.TXT"
    trust.write_text(pin, encoding="ascii")
    return built, rv_apply, trust, pin


def populate_guest_fixture(guest):
    guest.expect("mkdir /data/treetest && echo :d1", r"^:d1$")
    guest.expect("mkdir /data/treetest/sub && echo :d2", r"^:d2$")
    guest.expect("mkdir /data/treetest/sub/deep && echo :d3", r"^:d3$")
    guest.expect("echo a > /data/treetest/alpha.txt && echo :f1", r"^:f1$")
    guest.expect("echo b > /data/treetest/ignore.log && echo :f2", r"^:f2$")
    guest.expect("echo h > /data/treetest/.hidden && echo :f3", r"^:f3$")
    guest.expect("echo c > /data/treetest/sub/beta.txt && echo :f4", r"^:f4$")
    guest.expect("echo d > /data/treetest/sub/deep/gamma.txt && echo :f5", r"^:f5$")


def run_and_compare(guest, cmd_prefix, expected, arch):
    for name, flags in CASES:
        start = len(guest.lines)
        quoted = " ".join(f"'{f}'" if "*" in f else f for f in flags)
        guest.app(f"{cmd_prefix} {quoted} /data/treetest")
        actual = [
            line for line in guest.lines[start:]
            if line and not line.startswith(("user:/", "child exit=", "shell:", "Package ", "mkdir ", "echo ", "run ", ":"))
        ]
        if actual != expected[name]:
            raise RuntimeError(f"{arch} case {name} mismatch:\n  actual:   {actual!r}\n  expected: {expected[name]!r}")
    print(f"PASS: {arch} tree {TREE['VERSION']} matched host output for all {len(CASES)} depth/filter cases.")


def verify(sdk_zip, arm_gcc, clang, host_cc, output, pkg_dir):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as raw:
        work = Path(raw)
        sdk_dir = work / "sdk"
        with ZipFile(sdk_zip) as archive:
            archive.extractall(sdk_dir)
        src = TREE["obtain_upstream"](ROOT / "build/sdk-upstream/tree-1.8.0.tar.gz", work / "src")
        host_exe = TREE["build_host"](src, work, host_cc)
        fixture_dir = work / "treetest"
        make_fixture_tree(fixture_dir)
        expected = expected_outputs(host_exe, fixture_dir)
        print(f"Host tree {TREE['VERSION']} reference generated ({len(CASES)} cases).")

        outputs = {}
        for arch in ("aarch64", "riscv64", "x86_64"):
            cc = arm_gcc if arch == "aarch64" else clang
            elf = work / f"TREE-{arch}.ELF"
            TREE["build_target"](sdk_dir, arch, cc, src, work, elf)
            outputs[arch] = elf
            print(f"Built {arch}: {elf.stat().st_size} bytes")

        signed, rv_apply, trust, pin = build_signed_packages(work, outputs, pkg_dir)
        print(f"Published signed packages: aarch64={signed['aarch64'].stat().st_size}B, "
              f"riscv64={signed['riscv64'].stat().st_size}B "
              f"(x86_64 ELF={outputs['x86_64'].stat().st_size}B exceeds OUROSRP2 49152B member cap)")

        # AArch64: install from signed OUROSRP2 catalog via kernel package manager and run via pkgstart/pkgpath.
        arm_opr = work / "TREE.OPR"
        arm_opr.write_bytes(signed["aarch64"].read_bytes())
        arm_src = work / "arm-src.img"
        arm_disk = work / "arm.img"
        SDK["make_disk"]("aarch64", arm_src, [arm_opr])
        V7["format_copy"](arm_src, arm_disk, 32, path_cow=True, large_index=True)
        with CROSS["start"]("aarch64", arm_disk, output / "tree-aarch64.log", serial_socket=True) as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect(f"pkgtrust {pin}", "Package signing key pinned")
            guest.expect("pkginstall /boot/TREE.OPR tree 1.8.0", "Package ready tree 1.8.0")
            tree_path = guest.expect("pkgpath tree", r"^(/data/\.pkg/tree-[12])$").group(1) + "/main.elf"
            guest.expect("appshell", "OurOS EL0 shell")
            populate_guest_fixture(guest)
            run_and_compare(guest, f"run {tree_path}", expected, "aarch64")
            CROSS["stop"](guest, "aarch64")

        # RV64: install signed single-member package via extracted SDK pkgapply.elf.
        rv_apply_elf = work / "PKGAPPLY.ELF"
        SDK["compile_elf"](sdk_dir, "riscv64", clang, rv_apply_elf, *sorted((sdk_dir / "src").glob("*.c")))
        rv_src = work / "rv-src.img"
        rv_disk = work / "rv.img"
        SDK["make_disk"]("riscv64", rv_src, [rv_apply_elf, rv_apply, trust])
        V7["format_copy"](rv_src, rv_disk, 32, path_cow=True, large_index=True)
        with CROSS["start"]("riscv64", rv_disk, output / "tree-riscv64.log", serial_socket=True) as guest:
            CROSS["shell"](guest, "riscv64", True)
            guest.app("run /boot/PKGAPPLY.ELF /boot/TREEAPP.OPR /boot/PIN.TXT tree 1.8.0 /data/tree.elf",
                      "Signed service installed")
            populate_guest_fixture(guest)
            run_and_compare(guest, "run /data/tree.elf", expected, "riscv64")
            CROSS["stop"](guest, "riscv64")

        # x86_64 compiled cleanly from the extracted SDK above, but is not demonstrated at runtime here:
        # its large-model ELF (63200B) exceeds OUROSRP2's 49152B member cap and arch/x86_64/virt.c does
        # not yet implement UOS_SYS_READDIR.
        print(f"NOTE: x86_64 tree {TREE['VERSION']} compiled ({outputs['x86_64'].stat().st_size}B); "
              "skipped runtime/package publish (exceeds OUROSRP2 49152B member cap and UOS_SYS_READDIR is absent on x86_64).")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--arm-gcc", type=Path, default=DEFAULT_ARM_GCC)
    parser.add_argument("--clang", type=Path, default=DEFAULT_CLANG)
    parser.add_argument("--host-cc", type=Path, default=DEFAULT_CLANG)
    parser.add_argument("--output", type=Path, default=ROOT / "build/tree-port-test")
    parser.add_argument("--package-out", type=Path, default=ROOT / "build/tree-port/packages")
    args = parser.parse_args()
    verify(args.sdk.resolve(), args.arm_gcc.resolve(), args.clang.resolve(), args.host_cc.resolve(),
           args.output.resolve(), args.package_out.resolve())


if __name__ == "__main__":
    main()
