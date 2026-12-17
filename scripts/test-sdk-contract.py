"""Test the released SDK against AArch64, RV64 and x86_64 guests."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile
import zlib

ROOT = Path(__file__).resolve().parents[1]
SDK = runpy.run_path(str(ROOT / "scripts/test-sdk-delivery.py"))
CROSS = SDK["ARCH"]
REPO = SDK["REPO"]
V7 = runpy.run_path(str(ROOT / "scripts/test-v7-scale.py"))
ZLIB = ROOT / "build/zlib-port"
SOURCE = ZLIB / "zlib-1.4"
FIXTURE = b"OurOS upstream zlib persistent fixture\n"


def static_zlib(sdk, arch, cc, folder):
    files = [SOURCE / f"{name}.c" for name in (
        "adler32", "compress", "crc32", "deflate", "gzclose", "gzlib", "gzread", "gzwrite",
        "infback", "inflate", "inffast", "inftrees", "trees", "uncompr", "zutil")]
    app, fixture = folder / "ZEXAMPLE.ELF", folder / "ZPERSIST.ELF"
    flags = ["-D", "HAVE_UNISTD_H", "-D", "NO_STRERROR", "-I", SOURCE, "-I", sdk / "include/posix",
             "-D", "malloc=ouros_zlib_malloc", "-D", "calloc=ouros_zlib_calloc", "-D", "free=ouros_zlib_free"]
    runtime = ROOT / "user/runtime/zlib_port.c"
    wrapper = folder / "example-main.c"
    wrapper.write_text('int main(int, char **);\nint app_main(void) {\n'
                       '    char *args[] = {"ZEXAMPLE.ELF", "/data/example.gz", 0};\n'
                       '    return main(2, args);\n}\n',
                       encoding="ascii")
    SDK["compile_elf"](sdk, arch, cc, app, *flags, *files, runtime, ROOT / "user/runtime/zlib_file_port.c",
                       SOURCE / "test/example.c", wrapper)
    SDK["compile_elf"](sdk, arch, cc, fixture, *flags, *files, runtime, ROOT / "tests/zlib_persistent.c")
    return app, fixture


def compile_targets(sdk, work, gcc, clang):
    outputs = {}
    for arch in CROSS["ARCH"]:
        folder = work / arch
        folder.mkdir()
        cc = gcc if arch == "aarch64" else clang
        io, apply, service = [folder / name for name in ("CONTRACT.ELF", "PKGAPPLY.ELF", "WORKER.ELF")]
        SDK["compile_elf"](sdk, arch, cc, io, ROOT / "tests/sdk_contract.c")
        SDK["compile_elf"](sdk, arch, cc, apply, *sorted((sdk / "src").glob("*.c")))
        SDK["compile_elf"](sdk, arch, cc, service, ROOT / "tests/sdk_arch_service.c")
        if arch == "aarch64":
            zfiles = (ZLIB / "ZEXAMPLE.ELF", ZLIB / "ZPERSIST.ELF",
                      ROOT / "build/apps/LIBC.SO", ROOT / "build/apps/LD-OUROS.SO")
        else:
            zfiles = static_zlib(sdk, arch, cc, folder)
        outputs[arch] = (io, apply, service, *zfiles)
    return outputs


def catalogs(work, outputs):
    openssl = REPO["default_openssl"]()
    key = work / "catalog.key"
    subprocess.run([openssl, "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", key], check=True)
    entries = [{"name": "sdkworker", "version": "1", "arch": arch,
                "files": {"main.elf": str(files[2])}} for arch, files in outputs.items()]
    manifest = work / "catalog.json"
    good, bad, arm, rv = [work / name for name in ("GOOD.OPR", "BAD.OPR", "ARM.OPR", "RV.OPR")]
    manifest.write_text(json.dumps({"packages": entries}), encoding="ascii")
    blob, pin = REPO["build"](manifest, key, openssl)
    good.write_bytes(blob)
    bad.write_bytes(blob[:-1]+bytes([blob[-1]^1]))
    for entry,destination in zip(entries,(arm,rv)):
        manifest.write_text(json.dumps({"packages": [entry]}), encoding="ascii")
        destination.write_bytes(REPO["build"](manifest, key, openssl)[0])
    trust=work / "PIN.TXT"
    trust.write_text(pin,encoding="ascii")
    return good,bad,arm,rv,trust


def run_target(arch, disk, logs, config_written):
    with CROSS["start"](arch,disk,logs / f"{arch}.log",serial_socket=True) as guest:
        CROSS["shell"](guest,arch,True)
        if config_written:
            guest.app("run /boot/CONTRACT.ELF reopen", r"^PASS: positioned data reopened")
        else:
            guest.expect("write /data/sdk-config shared-value && echo ready", r"^ready$")
        guest.app("run /boot/CONTRACT.ELF write", r"^PASS: positioned vectors")
        guest.send("run /boot/CONTRACT.ELF locks")
        lock = guest.wait(r"^(PASS|UNSUPPORTED): numbered file locks").group(1)
        guest.wait(r"^child exit=0$")
        zlib_command="run -t 30 /boot/ZEXAMPLE.ELF /data/example.gz"
        guest.app(zlib_command, r"^gzgets\(\) after gzseek:", timeout=45)
        guest.app("run -t 30 /boot/ZPERSIST.ELF")
        apply="run /boot/PKGAPPLY.ELF"
        tail="/boot/PIN.TXT sdkworker 1 /data/sdkworker.elf"
        guest.app(f"{apply} /boot/BAD.OPR {tail}", "Invalid catalog or signing key", status=1)
        foreign="RV.OPR" if arch=="aarch64" else "ARM.OPR"
        guest.app(f"{apply} /boot/{foreign} {tail}", "No matching package architecture", status=2)
        guest.app(f"{apply} /boot/GOOD.OPR {tail}", "Signed service installed")
        guest.app("run /data/sdkworker.elf", "PASS: shared service configuration")
        guest.app(f"{apply} /boot/BAD.OPR {tail}", "Invalid catalog or signing key", status=1)
        CROSS["stop"](guest,arch)
    with CROSS["start"](arch,disk,logs / f"{arch}-reopen.log",serial_socket=True) as guest:
        CROSS["shell"](guest,arch,True)
        guest.app("run /boot/CONTRACT.ELF reopen", r"^PASS: positioned data reopened")
        guest.app("run /data/sdkworker.elf","PASS: shared service configuration")
        CROSS["stop"](guest,arch)
    fixture,_ = V7["read_file"](disk,"zlib-fixture.z")
    if hashlib.sha256(zlib.decompress(fixture)).digest()!=hashlib.sha256(FIXTURE).digest():
        raise RuntimeError(f"{arch}: decompressed payload mismatch")
    if gzip.decompress(V7["read_file"](disk,"example.gz")[0])!=b"hello, hello!\0":
        raise RuntimeError(f"{arch}: gzip example differs from its source bytes")
    for path,expected in (("sdk-result",b"shared-value"),("sdk-io",b"abcdef")):
        if V7["read_file"](disk,path)[0]!=expected:
            raise RuntimeError(f"{arch}: {path} differs after reopen")
    return {"positioned_vectors":"PASS","numbered_file_locks":lock,
            "zlib":"PASS","signed_service":"PASS","source_sha256":hashlib.sha256(FIXTURE).hexdigest()}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk",type=Path,required=True)
    parser.add_argument("--clang",type=Path,required=True)
    parser.add_argument("--arm-gcc",type=Path,default=next(ROOT.glob(".dist/arm-gnu-toolchain*/bin/aarch64-none-elf-gcc.exe")))
    parser.add_argument("--output",type=Path,default=ROOT / "build/sdk-contract")
    parser.add_argument("--service-out",type=Path,help="Export the verified signed service catalog and installers")
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    results={arch:{"outcome":"Pending"} for arch in CROSS["ARCH"]}
    with tempfile.TemporaryDirectory(dir=args.output.resolve()) as temp:
        work=Path(temp)
        sdk=work / "sdk"
        with ZipFile(args.sdk) as archive:
            archive.extractall(sdk)
        table=json.loads((sdk / "capabilities.json").read_text(encoding="ascii"))["targets"]
        binaries=compile_targets(sdk,work,args.arm_gcc.resolve(),args.clang.resolve())
        signed=catalogs(work,binaries)
        shared=work / "shared.img"
        for index,arch in enumerate(CROSS["ARCH"]):
            try:
                source=work / "boot.img"
                io,apply,_,*zfiles=binaries[arch]
                SDK["make_disk"](arch,source,[io,apply,*signed,*zfiles])
                if index:
                    V7["boot_partition"](source,shared)
                else:
                    SDK["V7"]["format_copy"](source,shared,64,path_cow=True,large_index=True)
                source.unlink()
                observed=run_target(arch,shared,args.output,index!=0)
                if V7["read_file"](shared,"sdkworker.elf")[0]!=binaries[arch][2].read_bytes():
                    raise RuntimeError(f"{arch}: installed executable differs from its catalog payload")
                expected_lock="PASS" if table[arch]["numbered_file_locks"] else "UNSUPPORTED"
                expected_zlib="shared-libc-gzip" if arch=="aarch64" else "static-libuos-gzip"
                expected_service="kernel-and-sdk" if arch=="aarch64" else "sdk"
                if not table[arch]["positioned_vectors"] or observed["numbered_file_locks"]!=expected_lock or \
                        table[arch]["zlib"]!=expected_zlib or table[arch]["signed_service"]!=expected_service:
                    raise RuntimeError(f"{arch}: capability declaration disagrees with the tested profile")
                results[arch]={"outcome":"PASS", **observed, "zlib_linkage":expected_zlib}
                print(f"PASS: {arch} SDK contract ({expected_lock.lower()} file locks, {expected_zlib}).")
            except Exception as error:
                results[arch]={"outcome":"FAIL","error":str(error)}
                raise
            finally:
                (args.output / "matrix.json").write_text(json.dumps(results,indent=2)+"\n",encoding="utf-8")
        if args.service_out:
            export_service(args.service_out,signed,binaries)


def export_service(destination,signed,binaries):
    good,*_,trust=signed
    destination.parent.mkdir(parents=True,exist_ok=True)
    with ZipFile(destination,"x",compression=ZIP_DEFLATED) as archive:
        archive.write(good,"SERVICE.OPR")
        archive.write(trust,"PIN.TXT")
        for arch,(_,apply,*_) in binaries.items():
            archive.write(apply,f"{arch}/PKGAPPLY.ELF")
        archive.writestr("README.txt",
                         "OurOS SDK service example. The included PIN.TXT is for this test catalog.\n"
                         "Provision signer fingerprints independently for other catalogs.\n"
                         "Copy your target's installer and SERVICE.OPR and PIN.TXT to /boot.\n"
                         "Create /data/sdk-config containing the twelve bytes shared-value.\n"
                         "run /boot/PKGAPPLY.ELF /boot/SERVICE.OPR /boot/PIN.TXT sdkworker 1 /data/sdkworker.elf\n"
                         "run /data/sdkworker.elf\n")
    with ZipFile(destination) as archive:
        if archive.testzip() or archive.read("SERVICE.OPR")!=good.read_bytes():
            raise ValueError("Service ZIP failed verification")


if __name__=="__main__":
    main()
