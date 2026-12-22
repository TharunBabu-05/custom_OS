"""Build from an extracted SDK and qualify an upstream app and signed deployment."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
ARCH = runpy.run_path(str(ROOT / "scripts/test-cross-arch.py"))
FAT = runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))
REPO = runpy.run_path(str(ROOT / "scripts/build-repository.py"))
V7 = runpy.run_path(str(ROOT / "scripts/mkfs-v7.py"))
UPSTREAM = "https://codeload.github.com/benhoyt/inih/tar.gz/refs/tags/r62"
UPSTREAM_HASH = "9c15fa751bb8093d042dae1b9f125eb45198c32c6704cd5481ccde460d4f8151"
INITEST = (
    "normal", "bad_section", "bad_comment", "user_error", "multi_line", "bad_multi",
    "bom", "duplicate_sections", "no_value", "long_section", "long_line", "name_only_after_error",
)
BUILDS = {"aarch64": "apps", "riscv64": "riscv64-virt", "x86_64": "x86_64-virt"}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def obtain_upstream(cache, directory):
    if not cache.exists():
        if os.environ.get("OUROS_OFFLINE") == "1":
            raise ValueError(f"Offline inih dependency missing: {cache}")
        cache.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(UPSTREAM, timeout=45) as response:
            blob = response.read(128 * 1024)
        if digest(blob) != UPSTREAM_HASH:
            raise ValueError("Upstream inih archive checksum mismatch")
        cache.write_bytes(blob)
    if digest(cache.read_bytes()) != UPSTREAM_HASH:
        raise ValueError("Cached inih archive checksum mismatch")
    with tarfile.open(cache, "r:gz") as archive:
        files = ["ini.c", "ini.h", "LICENSE.txt", "examples/ini_dump.c", "tests/unittest.c",
                 "tests/baseline_multi.txt", *(f"tests/{name}.ini" for name in INITEST)]
        for name in files:
            member = archive.getmember("inih-r62/" + name)
            if not member.isfile():
                raise ValueError(f"Expected a regular upstream file: {name}")
            target = directory / name
            target.parent.mkdir(parents=True, exist_ok=True)
            with archive.extractfile(member) as stream:
                target.write_bytes(stream.read())
    return directory


def compile_elf(sdk, arch, cc, output, *sources, posix=False, shared=False, cxx=False):
    argv = [sys.executable, sdk / "build.py", "--target", arch, "--cc", cc, "-o", output]
    if posix:
        argv.append("--posix")
    if shared:
        argv.append("--shared")
    if cxx:
        argv.append("--cxx")
    subprocess.run([*argv, *sources], cwd=output.parent, check=True)


def make_disk(arch, output, extras, *, libraries=()):
    apps = ROOT / "build" / BUILDS[arch]
    common = [apps / f"{name}.ELF" for name in ("SHELL", "HELLO", "ECHO", "CAT")]
    if arch == "aarch64":
        common.extend(apps / f"{name}.ELF" for name in ("HASH", "CP", "LS") if (apps / f"{name}.ELF").is_file())
    seed = ROOT / "build/riscv64-virt/data-v5.bin"
    FAT["write_disk"](output, seed, [*common, *extras], boot_sectors=258048,libraries=libraries)


def sdk_samples(sdk, args, work, logs):
    for arch in ARCH["ARCH"]:
        output = work / f"sample-{arch}"
        output.mkdir()
        cc = args.arm_gcc if arch == "aarch64" else args.clang
        sample = output / "SAMPLE.ELF"
        dynamic = output / "SHARED.ELF"
        posix = output / "PXCORE.ELF"
        cpp = output / "CPP.ELF"
        compile_elf(sdk, arch, cc, sample, sdk / "sample.c")
        compile_elf(sdk, arch, cc, dynamic, sdk / "sample.c", shared=True)
        compile_elf(sdk, arch, cc, posix, ROOT / "tests/sdk_posix_batch3.c", posix=True)
        cxx = cc.with_name(cc.name.replace("gcc", "g++") if arch=="aarch64" else cc.name.replace("clang", "clang++"))
        compile_elf(sdk, arch, cxx, cpp, sdk / "examples/cmake/cpp.cpp", cxx=True)
        disk = output / "sdk.img"
        target = sdk / "targets" / arch
        if arch=="aarch64":
            make_disk(arch, disk, [sample, dynamic, posix, cpp, target / "LIBC.SO", target / "LD-OUROS.SO"])
        else:
            make_disk(arch, disk, [sample, dynamic, posix, cpp], libraries=[target / "libuos.so"])
        with ARCH["start"](arch, disk, logs / f"sdk-{arch}.log") as guest:
            ARCH["shell"](guest, arch)
            guest.app("run /boot/SAMPLE.ELF", r"^PASS: OurOS host SDK sample\.$")
            guest.app("run /boot/SHARED.ELF", r"^PASS: OurOS host SDK sample\.$")
            guest.app("run /boot/PXCORE.ELF", r"^PASS: POSIX numeric IPv4/IPv6 lookup and descriptor adapters\.$")
            guest.app("run /boot/CPP.ELF", r"^PASS: freestanding C\+\+17 SDK\.$")
            ARCH["stop"](guest, arch)
        surface = "extended POSIX fixtures on AArch64" if arch == "aarch64" else "native runtime and POSIX core library"
        print(f"PASS: extracted SDK sample on {arch} ({surface})")


def signed_packages(output, app, daemon, license_path):
    openssl = REPO["default_openssl"]()
    key = output / "test.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", str(key)], check=True)
    license_copy = output / "license.txt"
    shutil.copyfile(license_path, license_copy)
    packages = []
    for version in ("1", "2"):
        asset = output / f"version{version}.txt"
        asset.write_text(f"package-version-{version}\n", encoding="ascii")
        packages.append({"name": "inidump", "version": version, "arch": "aarch64",
                         "requires": [{"name": "ini-runtime", "version": version}],
                         "files": {"main.elf": app.name, "license.txt": license_copy.name, "release.txt": asset.name}})
        packages.append({"name": "ini-runtime", "version": version, "arch": "any",
                         "files": {"release.txt": asset.name}})
    packages.append({"name": "sdksvc", "version": "1", "arch": "aarch64",
                     "files": {"main.elf": daemon.name}})
    manifest = output / "repository.json"
    manifest.write_text(json.dumps({"packages": packages}), encoding="utf-8")
    repo, pin = REPO["build"](manifest, key, openssl, force_v2=True)
    good, bad = output / "SDKREPO.OPR", output / "SDKBAD.OPR"
    good.write_bytes(repo)
    bad.write_bytes(repo[:-1] + bytes([repo[-1] ^ 1]))
    fixtures = []
    invalid = (("MISSING", "absent", "2"), ("WRONG", "ini-runtime", "9"), ("CYCLE", "ini-runtime", "2"))
    for filename, required, version in invalid:
        entry = {**packages[2], "requires": [{"name": required, "version": version}]}
        entries = [entry]
        if filename=="CYCLE":
            entries.append({**packages[3], "requires": [{"name": "inidump", "version": "2"}]})
        manifest.write_text(json.dumps({"packages": entries}), encoding="utf-8")
        catalog, _ = REPO["build"](manifest, key, openssl)
        path = output / f"{filename}.OPR"
        path.write_bytes(catalog)
        fixtures.append(path)
    return good, bad, pin, fixtures


def prepare(sdk, args, work):
    output = work / "distribution"
    output.mkdir()
    upstream = obtain_upstream(args.upstream_cache, work / "inih")
    app, test, service, posix = [output / x for x in ("INIDUMP.ELF", "INITEST.ELF", "SDKSVC.ELF", "POSIXT.ELF")]
    compile_elf(sdk, "aarch64", args.arm_gcc, app, upstream / "ini.c", upstream / "examples/ini_dump.c", posix=True)
    compile_elf(sdk, "aarch64", args.arm_gcc, test, upstream / "ini.c", upstream / "tests/unittest.c", posix=True)
    compile_elf(sdk, "aarch64", args.arm_gcc, posix, ROOT / "tests/sdk_posix.c", posix=True)
    compile_elf(sdk, "aarch64", args.arm_gcc, service, ROOT / "tests/sdk_service.c")
    repo, bad, pin, rejected = signed_packages(output, app, service, upstream / "LICENSE.txt")
    files = []
    for i, name in enumerate(INITEST):
        source = upstream / "tests" / f"{name}.ini"
        target = output / f"I{i:02}.INI"
        shutil.copyfile(source, target)
        files.append(target)
    image = work / "source.img"
    make_disk("aarch64", image, [app, test, posix, repo, bad, *rejected, *files])
    disk = work / "baseline.img"
    V7["format_copy"](image, disk, 48)
    return disk, pin, digest((upstream / "tests/baseline_multi.txt").read_bytes()), repo


def check_selection(guest, version, config_digest=None):
    slot = version
    guest.expect("pkglist", rf"^inidump {version}$")
    guest.expect("pkgpath inidump", rf"^/data/\.pkg/inidump-{slot}$")
    guest.expect(f"cat /data/.pkg/inidump-{slot}/release.txt", rf"^package-version-{version}$")
    guest.expect("pkgpath ini-runtime", rf"^/data/\.pkg/ini-runtime-{slot}$")
    guest.expect(f"cat /data/.pkg/ini-runtime-{slot}/release.txt", rf"^package-version-{version}$")
    guest.expect("appshell", "OurOS EL0 shell")
    if config_digest:
        guest.expect("sha256 /data/app-config.ini", rf"^{config_digest}  /data/app-config.ini$")
    guest.app(f"run /data/.pkg/inidump-{slot}/main.elf /data/app-config.ini", r"^one = This is a test$")
    guest.expect("exit", "App resources restored")


def library_retention(args, work, logs):
    folder = work / "library"
    folder.mkdir()
    gcc = args.arm_gcc
    ld = gcc.with_name("aarch64-none-elf-ld.exe")
    linker = ROOT / "user/runtime/user-pie.ld"
    dynamic = folder / "dynamic.ld"
    dynamic.write_text(linker.read_text().replace("    dynamic PT_DYNAMIC FLAGS(6);",
        "    dynamic PT_DYNAMIC FLAGS(6);\n    interpreter PT_INTERP FLAGS(4);").replace("    .hash :",
        "    .interp : { *(.interp) } :ro :interpreter\n    .hash :"), encoding="ascii")
    elf = folder / "PROBE.ELF"
    source = folder / "main.c"
    source.write_text(
        '#include "user.h"\nextern int version(void);\n'
        'int app_main(void) {\n'
        '    const char *value=version()==1 ? "runtime-one" : "runtime-two";\n'
        '    if (uos_argc()==1) { uos_puts(value);uos_puts("\\n");return 0; }\n'
        '    while (uos_replace("/tmp/pkg-version",value,11)==11) { (void)uos_sleep_ms(40); }\n'
        '    return 1;\n}\n', encoding="ascii")
    subprocess.run([gcc, "-c", "user/runtime/start.S", "-o", folder/"start.o"],
                   cwd=ROOT, check=True)
    flags = ["-Os", "-fPIC", "-ffreestanding", "-fno-stack-protector", "-Iinclude", "-Iuser/runtime"]
    subprocess.run([gcc,*flags,"-c",source,"-o",folder/"main.o"],cwd=ROOT,check=True)
    shared = ["--hash-style=sysv","--build-id=none","-z","now","-z","max-page-size=4096"]
    packages = []
    for number in (1, 2):
        implementation = folder / "version.c"
        implementation.write_text(f"int version(void) {{ return {number}; }}\n",encoding="ascii")
        library=folder/f"runtime{number}.so"
        subprocess.run([gcc,*flags,"-c",implementation,"-o",folder/"version.o"],cwd=ROOT,check=True)
        subprocess.run([ld,*shared,"-shared","-soname","PINTEST.SO","-T",linker,"-o",library,folder/"version.o"],
                       check=True)
        packages.extend(({"name":"pinapp","version":str(number),"arch":"aarch64",
                          "requires":[{"name":"pinruntime","version":str(number)}],"files":{"main.elf":elf.name}},
                         {"name":"pinruntime","version":str(number),"arch":"aarch64","files":{"pintest.so":library.name}}))
    subprocess.run([ld,*shared,"-pie","-dynamic-linker","/boot/LD-OUROS.SO","-T",dynamic,
                    "-o",elf,folder/"start.o",folder/"main.o",folder/"runtime1.so"],check=True)
    openssl=REPO["default_openssl"]()
    key=folder/"test.key"
    subprocess.run([openssl,"ecparam","-name","prime256v1","-genkey","-noout","-out",key],check=True)
    manifest=folder/"catalog.json"
    manifest.write_text(json.dumps({"packages":packages}),encoding="ascii")
    catalog,pin=REPO["build"](manifest,key,openssl)
    repo=folder/"PIN.OPR"
    repo.write_bytes(catalog)
    source_disk,disk=folder/"source.img",folder/"data.img"
    make_disk("aarch64",source_disk,[repo, ROOT/"build/apps/LD-OUROS.SO"])
    V7["format_copy"](source_disk,disk,32)
    with ARCH["start"]("aarch64",disk,logs/"library-retention.log") as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect(f"pkgtrust {pin}","Package signing key pinned")
        guest.expect("pkginstall /boot/PIN.OPR pinapp 1","Package ready pinapp 1")
        guest.expect("pkgservice pinapp 1001 1002 64 1 hold","Package service started")
        guest.expect("cat /tmp/pkg-version","^runtime-one$")
        guest.expect("pkginstall /boot/PIN.OPR pinapp 2","Package ready pinapp 2")
        guest.expect("pkgprune pinruntime","Package operation failed")
        guest.expect("pkgstart pinapp","^runtime-two$")
        guest.expect("cat /tmp/pkg-version","^runtime-one$")
        guest.expect("pkgremove pinruntime","Package operation failed")
        guest.expect("svc stop pinapp","active=no")
        guest.expect("svc forget pinapp","Service forgotten")
        guest.expect("pkgprune pinruntime","Inactive package slot reclaimed")
        guest.expect("fileinfo","Open files: 0/16")
        guest.poweroff()
    print("PASS: running service retained its old library while new launches used the new dependency.")


def deployment(args, sdk, work, logs):
    disk, pin, baseline, repo = prepare(sdk, args, work)
    config = "/data/app-config.ini"
    with ARCH["start"]("aarch64", disk, logs / "deploy.log") as guest:
        guest.boot(data_expected="/data: OurFS v7")
        guest.expect("appshell", "OurOS EL0 shell")
        guest.app("run /boot/POSIXT.ELF", r"^PASS: SDK POSIX buffering")
        guest.expect(f"cp /boot/I00.INI {config} && echo config-ready", r"^config-ready$")
        before = guest.expect(f"sha256 {config}", rf"^([0-9a-f]{{64}})  {config}$").group(1)
        guest.expect("cd /tmp && echo test-cwd", r"^test-cwd$")
        for i, name in enumerate(INITEST):
            guest.expect(f"cp /boot/I{i:02}.INI {name}.ini && echo input-ready", r"^input-ready$")
        guest.expect("runio - /data/ini-suite.txt /boot/INITEST.ELF", r"^child exit=0$")
        guest.expect("sha256 /data/ini-suite.txt", rf"^{baseline}  /data/ini-suite.txt$")
        guest.expect("exit", "App resources restored")
        guest.send(f"pkgtrust {pin}")
        guest.expect("pkgtrust save", "Package trust.*saved")
        guest.expect("pkginstall /boot/SDKREPO.OPR inidump 1", "Package ready inidump 1")
        guest.expect("pkginstall /boot/SDKBAD.OPR inidump 2", "Package operation failed")
        for fixture in ("MISSING", "WRONG", "CYCLE"):
            guest.expect(f"pkginstall /boot/{fixture}.OPR inidump 2", "Package operation failed")
        guest.expect("pkgremove ini-runtime", "Package operation failed")
        check_selection(guest, "1")
        guest.expect("pkginstall /boot/SDKREPO.OPR sdksvc 1", "Package ready sdksvc 1")
        guest.send("pkgservice sdksvc 1001 1002 48 1")
        guest.wait("^Package service started.$")
        guest.expect("svc status sdksvc", r"name=sdksvc .*active=yes")
        guest.expect("cat /tmp/sdk-health", r"^healthy$")
        guest.expect("pkgremove sdksvc", "Package operation failed")
        guest.send("rm /tmp/sdk-health")
        guest.send("svc restart sdksvc")
        guest.wait("Service restarted.")
        guest.expect("cat /tmp/sdk-health", r"^healthy$")
        guest.expect("svc stop sdksvc", r"name=sdksvc .*active=no")
        guest.expect("svc forget sdksvc", "Service forgotten")
        guest.expect("pkgremove sdksvc", "Package removed sdksvc")
        guest.expect("svc list", "No configured services.")
        guest.expect("fileinfo", "Open files: 0/16")
        guest.expect("procbudget", "Services pages used=0")
        guest.poweroff()

    for boundary in (1, 2, 3):
        trial = work / f"cut-{boundary}.img"
        shutil.copyfile(disk, trial)
        with ARCH["start"]("aarch64", trial, logs / f"cut-{boundary}.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect(f"pkginstallcut {boundary} /boot/SDKREPO.OPR inidump 2",
                         rf"^Package cut point {boundary}$")
            guest.process.kill()
        with ARCH["start"]("aarch64", trial, logs / f"reopen-{boundary}.log") as guest:
            guest.boot(data_expected="/data: OurFS v7")
            guest.expect("datacheck", "PASS: OurFS v7 inode reachability")
            check_selection(guest, "2" if boundary==3 else "1", before)
            guest.expect("pkginstall /boot/SDKREPO.OPR inidump 2", "Package ready inidump 2")
            check_selection(guest, "2", before)
            guest.poweroff()
    print("PASS: upstream inih baseline, persistent configuration, signed service lifecycle and three package cut points.")
    if args.package_out:
        args.package_out.parent.mkdir(parents=True, exist_ok=True)
        stage = work / "verified-package.zip"
        with ZipFile(stage,"x",compression=8) as archive:
            archive.write(repo,"SDKREPO.OPR")
            archive.write(repo.with_name("license.txt"),"LICENSE.txt")
            archive.writestr("TRUST.TXT",pin+"\n")
        with ZipFile(stage) as archive:
            if archive.testzip() is not None or archive.read("SDKREPO.OPR")!=repo.read_bytes():
                raise ValueError("Package archive validation failed")
        shutil.copyfile(stage,args.package_out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--arm-gcc", type=Path)
    parser.add_argument("--clang", type=Path, default=ROOT / ".dist/msys-clang/clang64/bin/clang.exe")
    parser.add_argument("--upstream-cache", type=Path, default=ROOT / "tests/fixtures/inih/inih-r62.tar.gz")
    parser.add_argument("--samples-only", action="store_true")
    parser.add_argument("--deployment-only", action="store_true")
    parser.add_argument("--package-out", type=Path, help="Write the verified signed fixture and public trust pin")
    args = parser.parse_args()
    if args.arm_gcc is None:
        args.arm_gcc = next((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin/aarch64-none-elf-gcc.exe"), None)
        if args.arm_gcc is None:
            parser.error("Provide --arm-gcc or install the Arm toolchain with setup-windows.ps1")
    args.arm_gcc = args.arm_gcc.resolve(strict=True)
    args.clang = args.clang.resolve(strict=True)
    parent = ROOT / "build/sdk-delivery"
    parent.mkdir(parents=True, exist_ok=True)
    logs = Path(tempfile.mkdtemp(dir=parent))
    print(f"UART logs: {logs}", flush=True)
    with tempfile.TemporaryDirectory(dir=logs) as folder:
        work = Path(folder)
        sdk = work / "extracted-sdk"
        with ZipFile(args.sdk) as archive:
            archive.extractall(sdk)
        if not args.deployment_only:
            sdk_samples(sdk, args, work, logs)
        if not args.samples_only:
            deployment(args, sdk, work, logs)
            library_retention(args, work, logs)


if __name__ == "__main__":
    main()
