"""Build the extracted CMake SDK example and qualify the Yxml utility."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
XML = runpy.run_path(str(ROOT / "scripts/sdk-xml.py"))
ARCH = SDK["ARCH"]
POSIX = ROOT / "tests/sdk_posix_portability.c"


def utility_package(destination, work, binaries):
    repo = SDK["REPO"]
    openssl = repo["default_openssl"]()
    key = work / "utility.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    license_path = work / "LICENSE"
    source = (XML["SOURCE"] / "yxml.c").read_text(encoding="ascii")
    license_path.write_text(source[:source.index("*/")+2].strip() + "\n", encoding="ascii")
    catalogs = {}
    manifest = work / "utility.json"
    pin = None
    for arch,binary in binaries.items():
        compat = binary.with_name("compat.txt")
        compat.write_text(f"sdk=1\nabi=1\nabi_minor=1\narch={arch}\nrequires=native\n",encoding="ascii")
        entry = {"name":"yxml","version":"1","arch":arch,
                 "files":{"main.elf":str(binary),"compat.txt":str(compat),"license.txt":str(license_path)}}
        manifest.write_text(json.dumps({"packages":[entry]}),encoding="ascii")
        catalogs[arch],pin = repo["build"](manifest,key,openssl,force_v2=True)
    with ZipFile(destination, "x", compression=ZIP_DEFLATED) as archive:
        archive.write(license_path,"LICENSE")
        for arch,binary in binaries.items():
            compat = binary.with_name("compat.txt")
            archive.write(binary,f"{arch}/XMLTEST.ELF")
            archive.write(compat,f"{arch}/compat.txt")
            archive.writestr(f"{arch}/YXML.OPR",catalogs[arch])
        archive.writestr("PIN.TXT",pin)
        archive.writestr("README.txt",f"Yxml {XML['REVISION']} (MIT). Requires OurOS native ABI v1.\n"
            "Run XMLTEST.ELF PATH or pipe a document through XMLTEST.ELF.\n"
            "The upstream tokenizer reports malformed input with the final token 'error'.\n"
            "Each target has its own YXML.OPR. PIN.TXT identifies the build signing key.\n")
    with ZipFile(destination) as archive:
        if archive.testzip() or any(archive.read(f"{arch}/YXML.OPR")!=data for arch,data in catalogs.items()):
            raise ValueError("Yxml package post-write verification failed")
    for arch,binary in binaries.items():
        (binary.parent/"YXML.OPR").write_bytes(catalogs[arch])
        (binary.parent/"PIN.TXT").write_text(pin,encoding="ascii")


def verify(args, work):
    sdk = work / "extracted sdk"
    with ZipFile(args.sdk) as archive:
        archive.extractall(sdk)
    xml = work / "upstream"
    documents = XML["prepare"](xml,args.host_compiler)
    binaries = {}
    matrix = {}
    boot_files = {}
    if args.posix_host:
        host = work / "posix-host"
        subprocess.run([args.posix_host,"-std=c11",POSIX,"-o",host],check=True)
        folder = work / "host-data"
        folder.mkdir()
        (folder / "payload").write_bytes(b"hello")
        subprocess.run([host,host,folder],check=True)
    for arch in ARCH["ARCH"]:
        folder = work / arch
        folder.mkdir()
        compiler = args.arm_gcc if arch=="aarch64" else args.clang
        subprocess.run([args.cmake,"-S",sdk/"examples/cmake","-B",folder,"-G","Ninja",
            f"-DCMAKE_MAKE_PROGRAM={args.ninja}",f"-DCMAKE_C_COMPILER={compiler}",
            f"-DCMAKE_TOOLCHAIN_FILE={sdk/'cmake/OurOSToolchain.cmake'}",f"-DOUROS_TARGET={arch}"],check=True)
        subprocess.run([args.cmake,"--build",folder],check=True)
        exe,driver = folder/"CMAKEAPP.ELF",folder/"XMLTEST.ELF"
        machine = {"aarch64":183,"riscv64":243,"x86_64":62}[arch]
        header = exe.read_bytes()[:64]
        if header[:6]!=b"\x7fELF\x02\x01" or int.from_bytes(header[18:20],"little")!=machine:
            raise ValueError(f"CMake produced the wrong executable for {arch}")
        SDK["compile_elf"](sdk,arch,compiler,driver,"-I",xml,"-I",xml/"shim",xml/"yxml.c",xml/"driver.c")
        installer=folder/"PKGAPPLY.ELF"
        SDK["compile_elf"](sdk,arch,compiler,installer,*sorted((sdk/"src").glob("*.c")))
        extras = [exe,folder/"CMAKEDYN.ELF",driver,*documents]
        extras.append(installer)
        if args.meson:
            ar=compiler.with_name("aarch64-none-elf-ar.exe" if arch=="aarch64" else "llvm-ar.exe")
            strip=compiler.with_name("aarch64-none-elf-strip.exe" if arch=="aarch64" else "llvm-strip.exe")
            cross_file=folder/"our-os.ini"
            native_file=folder/"host.ini"
            meson_build=folder/"meson-build"
            native_file.write_text(f"[binaries]\nc = {args.host_compiler.as_posix()!r}\n",encoding="utf-8")
            environment={**os.environ,"PATH":str(args.ninja.parent)+os.pathsep+os.environ.get("PATH","")}
            subprocess.run([sys.executable,sdk/"build.py","meson-cross","--target",arch,
                "--cc",compiler,"--ar",ar,"--strip",strip,"-o",cross_file],check=True)
            subprocess.run([sys.executable,"-m","mesonbuild.mesonmain","setup",meson_build,sdk,
                            "--cross-file",cross_file,"--native-file",native_file],check=True,env=environment)
            subprocess.run([sys.executable,"-m","mesonbuild.mesonmain","compile","-C",meson_build],
                           check=True,env=environment)
            extras.append(meson_build/"MESONAPP.ELF")
        target = sdk / "targets" / arch
        libraries = []
        if arch=="aarch64":
            extras.extend([target/"LIBC.SO",target/"LD-OUROS.SO"])
        else:
            libraries.append(target/"libuos.so")
        if arch=="aarch64":
            fixture = folder/"PXPORT.ELF"
            SDK["compile_elf"](sdk,arch,compiler,fixture,POSIX,posix=True)
            extras.append(fixture)
        binaries[arch]=driver
        boot_files[arch]=(extras,libraries)
    utility_archive=work/"OurOS-Yxml.zip"
    utility_package(utility_archive,work,binaries)
    for arch in ARCH["ARCH"]:
        folder=binaries[arch].parent
        extras,libraries=boot_files[arch]
        extras.extend([folder/"YXML.OPR",folder/"PIN.TXT"])
        source, disk = folder/"source.img",folder/"guest.img"
        SDK["make_disk"](arch,source,extras,libraries=libraries)
        SDK["V7"]["format_copy"](source,disk,32)
        with ARCH["start"](arch,disk,args.output/f"{arch}.log",serial_socket=True) as guest:
            ARCH["shell"](guest,arch,True)
            guest.app("run /boot/CMAKEAPP.ELF",r"^PASS: CMake SDK static libraries\.$")
            guest.app("run /boot/CMAKEDYN.ELF",r"^PASS: CMake SDK static libraries\.$")
            if args.meson:
                guest.app("run /boot/MESONAPP.ELF",r"^PASS: OurOS host SDK sample\.$")
            XML["verify"](guest)
            guest.expect("cat /boot/VALID.XML | /boot/XMLTEST.ELF",r"^elemstart root$")
            guest.wait(r"^ok$")
            guest.wait(r"^pipeline exit=0$")
            guest.app("run /boot/PKGAPPLY.ELF /boot/YXML.OPR /boot/PIN.TXT yxml 1 /data/yxml.elf",
                      "Signed service installed")
            guest.send("run /data/yxml.elf /boot/VALID.XML")
            guest.wait(r"^elemstart root$")
            guest.wait(r"^ok$")
            guest.wait(r"^child exit=0$")
            guest.expect("rm /data/yxml.elf && echo removed",r"^removed$")
            if arch=="aarch64":
                guest.expect("exit","App resources restored")
                guest.expect("utc set 2026-01-01T00:00:00Z","source=operator")
                guest.expect("appshell","OurOS EL0 shell")
                guest.expect("mkdir /data/posix && write /data/posix/payload hello && echo ready",r"^ready$")
                guest.send("run /boot/PXPORT.ELF /boot/PXPORT.ELF /data/posix")
                for result in ("spawn, exec error and wait status","relative file metadata",
                               "directory stream and rewind","monotonic, UTC and sleep"):
                    guest.wait(rf"^PASS: POSIX {result}\.$")
                guest.wait(r"^child exit=0$")
            ARCH["stop"](guest,arch)
        matrix[arch]={"cmake":"PASS","yxml":"PASS","signed_utility":"PASS",
                      "meson":"PASS" if args.meson else "NOT_RUN",
                      "posix_extended":"PASS" if arch=="aarch64" else "UNSUPPORTED"}
    report = {"sdk_sha256":hashlib.sha256(args.sdk.read_bytes()).hexdigest(),
              "host_posix":"PASS" if args.posix_host else "NOT_RUN","targets":matrix}
    utility_archive.replace(args.output/"OurOS-Yxml.zip")
    (args.output/"portability.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("sdk","arm-gcc","clang","host-compiler","cmake","ninja","output"):
        parser.add_argument(f"--{name}",type=Path,required=True)
    parser.add_argument("--posix-host",type=Path,help="A hosted POSIX C compiler for the same conformance source")
    parser.add_argument("--meson",action="store_true",help="Build and boot the Meson example using the installed Python package")
    args = parser.parse_args()
    for name,value in vars(args).items():
        if isinstance(value,Path):
            setattr(args,name,value.resolve(strict=name!="output"))
    args.output.mkdir(parents=True,exist_ok=True)
    with TemporaryDirectory(dir=args.output) as temp:
        verify(args,Path(temp))


if __name__=="__main__":
    main()
