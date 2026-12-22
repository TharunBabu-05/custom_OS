"""Test the released SDK against AArch64, RV64 and x86_64 guests."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import struct
import sys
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
XML = runpy.run_path(str(ROOT / "scripts/sdk-xml.py"))
LIBRARIES = runpy.run_path(str(ROOT / "scripts/sdk-rv64-libraries.py"))
DESCRIPTOR_CHECKS = (
    "mixed-file-pipe-socket and duplicate rows",
    "timeout and TCP half-close",
    "close and clean slot reuse",
    "pipe EOF after writer teardown",
)


def descriptor_checks(guest):
    guest.send("/boot/MIXPOLL.ELF producer | /boot/MIXPOLL.ELF")
    for operation in DESCRIPTOR_CHECKS:
        guest.wait(f"^PASS: descriptor {operation}\\.$")
    result = guest.wait(r"^pipeline exit=(\d+)$")[1]
    if result != "0":
        raise RuntimeError(f"Descriptor pipeline exited with {result}. See {guest.log}")
    guest.expect("cat /data/poll-io", r"^disk$")
    guest.app("run -t 1 /boot/MIXPOLL.ELF cancel","^PASS: poll armed on an idle listener",status=124,timeout=8)
    guest.app("run /boot/MIXPOLL.ELF reopen","^PASS: descriptor listener reclaimed after cancellation")


def descriptor_matrix(sdk, args, work):
    results = {}
    for arch in CROSS["ARCH"]:
        try:
            folder = work / arch
            folder.mkdir()
            fixture = folder / "MIXPOLL.ELF"
            compiler = args.arm_gcc if arch == "aarch64" else args.clang
            SDK["compile_elf"](sdk, arch, compiler.resolve(), fixture, ROOT / "tests/mixed_poll.c")
            source, disk = folder / "boot.img", folder / "test.img"
            SDK["make_disk"](arch, source, [fixture])
            SDK["V7"]["format_copy"](source, disk, 64, large_index=True)
            with CROSS["start"](arch, disk, args.output / f"{arch}.log", serial_socket=True, network=True) as guest:
                if arch == "aarch64":
                    guest.boot(data_expected="/data: OurFS v7", net=True)
                    guest.expect("appshell", "OurOS EL0 shell")
                else:
                    CROSS["shell"](guest, arch, True)
                descriptor_checks(guest)
                CROSS["stop"](guest, arch)
            results[arch] = {"outcome": "PASS", "operations": descriptor_operations(arch)}
        except (RuntimeError, OSError, subprocess.SubprocessError) as error:
            results[arch] = {"outcome": "FAIL", "error": str(error)}
        print(f"{arch}: {results[arch]['outcome']}")
    (args.output / "descriptors.json").write_text(json.dumps(results, indent=2)+"\n", encoding="utf-8")
    if any(entry["outcome"] != "PASS" for entry in results.values()):
        raise SystemExit(1)


def descriptor_operations(arch):
    operations = [*DESCRIPTOR_CHECKS, "native event and poll deadlines", "concurrent durable file writes", "process budget cancellation",
                  "listener reclaimed after process exit"]
    if arch == "x86_64":
        operations.append("pipeline producer pinned to an AP")
    return operations


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream,"sha256").hexdigest()


def boot_sha(path):
    with path.open("rb") as stream:
        mbr=stream.read(512)
        first,count=struct.unpack_from("<II",mbr,454)
        if mbr[510:]!=b"\x55\xaa" or not first or not count or (first+count)*512>path.stat().st_size:
            raise ValueError(f"Invalid boot image {path}")
        stream.seek(first*512)
        result=hashlib.sha256()
        for offset in range(0,count*512,1024*1024):
            result.update(stream.read(min(1024*1024,count*512-offset)))
        return result.hexdigest()


def kernel_path(arch):
    return ROOT / {"aarch64":"build/handoff-test/kernel.bin",
                   "riscv64":"build/riscv64-virt/OurOS-QEMU-RV64.img",
                   "x86_64":"build/x86_64-virt/OurOS-QEMU-x86_64.img"}[arch]


def verify_report(report,sdk,images):
    if report.get("schema")!=2 or report.get("sdk_sha256")!=sha(sdk):
        raise ValueError("Stale SDK capability report: SDK ZIP SHA-256 differs")
    if set(images)!=set(CROSS["ARCH"]):
        raise ValueError("Replay requires one boot image per architecture")
    for arch,image in images.items():
        entry=report.get("targets",{}).get(arch,{})
        if entry.get("outcome")!="PASS" or entry.get("boot_image_sha256")!=sha(image) or \
                entry.get("boot_partition_sha256")!=boot_sha(image) or \
                entry.get("kernel_sha256")!=sha(kernel_path(arch)):
            raise ValueError(f"{arch}: stale or incomplete SDK capability report")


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


def compile_targets(sdk, work, gcc, clang, xml):
    outputs = {}
    project=work / "generated project"
    subprocess.run([sys.executable,sdk/"build.py","init",project],check=True)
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
        sample,poll,xml_test=(folder/name for name in ("PROJECT.ELF","MIXPOLL.ELF","XMLTEST.ELF"))
        SDK["compile_elf"](sdk,arch,cc,sample,project/"main.c",project/"message.c")
        SDK["compile_elf"](sdk,arch,cc,poll,ROOT/"tests/mixed_poll.c")
        SDK["compile_elf"](sdk,arch,cc,xml_test,"-I",xml,"-I",xml/"shim",xml/"yxml.c",xml/"driver.c")
        outputs[arch] = (io, apply, service, *zfiles, sample, poll, xml_test)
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
    with CROSS["start"](arch,disk,logs / f"{arch}.log",serial_socket=True,network=True) as guest:
        if arch=="aarch64":
            guest.boot(data_expected="/data: OurFS v7",net=True)
            guest.expect("appshell","OurOS EL0 shell")
        else:
            CROSS["shell"](guest,arch,True)
        guest.app("run /boot/PROJECT.ELF",r"^PASS: OurOS SDK project\.$")
        guest.app("run /boot/CONTRACT.ELF caps",rf"^PASS: live ABI 1\.1 arch={arch} features=")
        XML["verify"](guest)
        descriptor_checks(guest)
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

def verify_rv_libraries(work,logs,cc,installer):
    fixtures,variants=LIBRARIES["prepare"](work/"rv-library-fixtures",cc,REPO)
    disk=work/"rv-libraries.img"
    source=work/"rv-boot.img"
    for case,libs in variants.items():
        SDK["make_disk"]("riscv64",source,[installer,*fixtures],libraries=libs)
        if case=="good":
            SDK["V7"]["format_copy"](source,disk,32,path_cow=True,large_index=True)
        else:
            V7["boot_partition"](source,disk)
        with CROSS["start"]("riscv64",disk,logs/f"rv-libraries-{case}.log",serial_socket=True) as guest:
            CROSS["shell"](guest,"riscv64",True)
            if case=="good":
                guest.app("run /boot/PKGAPPLY.ELF /boot/GRAPH.OPR /boot/GRAPH.TXT sdkgraph 1 /data/graph.elf",
                          "Signed service installed")
                guest.app("run /data/graph.elf","^PASS: signed RV64 library graph")
            else:
                guest.expect("run /data/graph.elf","^shell: launch/wait failed$")
                guest.app("run /boot/HELLO.ELF","^Hello from")
            CROSS["stop"](guest,"riscv64")
        log=(logs/f"rv-libraries-{case}.log").read_text(encoding="utf-8")
        if "leaked" in log or "FATAL" in log:
            raise ValueError(f"riscv64: {case} library graph failed to clean up")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk",type=Path,required=True)
    parser.add_argument("--clang",type=Path)
    parser.add_argument("--descriptor-only",action="store_true")
    parser.add_argument("--host-compiler",type=Path)
    parser.add_argument("--verify-report",type=Path)
    parser.add_argument("--boot-image",action="append",default=[],metavar="ARCH=PATH")
    parser.add_argument("--keep-boot-fixtures",type=Path)
    parser.add_argument("--arm-gcc",type=Path,default=next(ROOT.glob(".dist/arm-gnu-toolchain*/bin/aarch64-none-elf-gcc.exe")))
    parser.add_argument("--output",type=Path,default=ROOT / "build/sdk-contract")
    parser.add_argument("--service-out",type=Path,help="Export the verified signed service catalog and installers")
    args=parser.parse_args()
    if args.verify_report:
        pairs=[item.split("=",1) for item in args.boot_image]
        images={arch:Path(path) for arch,path in pairs}
        if len(images)!=len(pairs):
            parser.error("Duplicate boot image architecture")
        verify_report(json.loads(args.verify_report.read_text(encoding="utf-8")),args.sdk,images)
        print("PASS: SDK capability report matches the SDK ZIP, boot partitions and kernels.")
        return
    if not args.clang or (not args.descriptor_only and not args.host_compiler):
        parser.error("Use --clang and --host-compiler for the live contract")
    args.output.mkdir(parents=True,exist_ok=True)
    results={arch:{"outcome":"Pending"} for arch in CROSS["ARCH"]}
    with tempfile.TemporaryDirectory(dir=args.output.resolve()) as temp:
        work=Path(temp)
        sdk=work / "installed sdk"
        with ZipFile(args.sdk) as archive:
            archive.extractall(sdk)
        if args.descriptor_only:
            descriptor_matrix(sdk, args, work)
            return
        table=json.loads((sdk / "capabilities.json").read_text(encoding="ascii"))["targets"]
        xml=work/"upstream xml"
        documents=XML["prepare"](xml,args.host_compiler.resolve())
        binaries=compile_targets(sdk,work,args.arm_gcc.resolve(),args.clang.resolve(),xml)
        signed=catalogs(work,binaries)
        shared=work / "shared.img"
        for index,arch in enumerate(CROSS["ARCH"]):
            try:
                source=work / "boot.img"
                migration_record=None
                io,apply,_,*zfiles=binaries[arch]
                SDK["make_disk"](arch,source,[io,apply,*signed,*zfiles,*documents])
                if index:
                    migrated=work / f"migrated-{arch}.img"
                    with tempfile.TemporaryDirectory(dir=work) as migration:
                        migration_record=V7["migrate_backup"](shared,source,migrated,args.host_compiler.resolve(),Path(migration))
                    shared=migrated
                else:
                    SDK["V7"]["format_copy"](source,shared,64,path_cow=True,large_index=True)
                source.unlink()
                identity={"boot_image_sha256":sha(shared),"boot_partition_sha256":boot_sha(shared),
                          "kernel_sha256":sha(kernel_path(arch))}
                if args.keep_boot_fixtures:
                    args.keep_boot_fixtures.mkdir(parents=True,exist_ok=True)
                    shutil.copyfile(shared,args.keep_boot_fixtures/f"{arch}.img")
                observed=run_target(arch,shared,args.output,index!=0)
                if arch=="riscv64":
                    verify_rv_libraries(work,args.output,args.clang.resolve(),apply)
                    observed["library_graph"]="PASS"
                if V7["read_file"](shared,"sdkworker.elf")[0]!=binaries[arch][2].read_bytes():
                    raise RuntimeError(f"{arch}: installed executable differs from its catalog payload")
                expected_lock="PASS" if table[arch]["numbered_file_locks"] else "UNSUPPORTED"
                expected_zlib="shared-libc-gzip" if arch=="aarch64" else "static-libuos-gzip"
                expected_service="kernel-and-sdk" if arch=="aarch64" else "sdk"
                if not table[arch]["positioned_vectors"] or observed["numbered_file_locks"]!=expected_lock or \
                        table[arch]["zlib"]!=expected_zlib or table[arch]["signed_service"]!=expected_service:
                    raise RuntimeError(f"{arch}: capability declaration disagrees with the tested profile")
                results[arch]={"outcome":"PASS", **identity, **observed, "zlib_linkage":expected_zlib,
                               "backup_migration":migration_record,
                               "bootstrap":"PASS","yxml":"PASS","readiness":{"verified":["pipeline stdin","file","TCP"],
                               "checks":descriptor_operations(arch),
                               "gaps":["explicit user cancellation during poll","same descriptor closed by another thread"]}}
                print(f"PASS: {arch} SDK contract ({expected_lock.lower()} file locks, {expected_zlib}).")
            except Exception as error:
                results[arch]={"outcome":"FAIL","error":str(error)}
                raise
            finally:
                report={"schema":2,"sdk_sha256":sha(args.sdk),"yxml_revision":XML["REVISION"],"targets":results}
                (args.output / "matrix.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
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
