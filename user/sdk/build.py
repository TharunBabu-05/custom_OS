"""Build an ELF from a released OurOS SDK and an external cross-compiler."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

SDK = Path(__file__).resolve().parent
FLAGS = {
    "aarch64": ["-mcpu=cortex-a53"],
    "riscv64": ["--target=riscv64-none-elf", "-march=rv64gc", "-mabi=lp64",
                "-mcmodel=medany", "-mno-relax", "-msmall-data-limit=0"],
    "x86_64": ["--target=x86_64-none-elf", "-mcmodel=large", "-mno-red-zone"],
}

PROJECT = {
    "main.c": '#include "libc.h"\n#include "message.h"\n\n'
              'int app_main(void)\n{\n    puts(project_message());\n    return 0;\n}\n',
    "message.c": '#include "message.h"\n\nconst char *project_message(void)\n'
                 '{\n    return "PASS: OurOS SDK project.";\n}\n',
    "message.h": '#ifndef PROJECT_MESSAGE_H\n#define PROJECT_MESSAGE_H\n'
                 'const char *project_message(void);\n#endif\n',
}


def init_project(argv):
    parser = argparse.ArgumentParser(prog="build.py init", description="Create a multi-file OurOS application.")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args(argv)
    args.directory.mkdir()
    for name, contents in PROJECT.items():
        (args.directory / name).write_text(contents, encoding="utf-8")
    (args.directory / "README.md").write_text(
        "Build from this directory using the installed SDK.\n\n"
        '`python "<sdk>/build.py" --target aarch64 --cc "<gcc>" -o PROJECT.ELF main.c message.c`\n\n'
        "For riscv64 or x86_64 select that target and pass Clang.\n", encoding="utf-8")


def load_capabilities():
    return json.loads((SDK / "capabilities.json").read_text(encoding="utf-8"))


def check_compat(manifest_path, target):
    caps = load_capabilities()
    info = caps["targets"][target]
    supported = set(info.get("features", []))
    sdk_version = int(caps.get("sdk_version", 1))
    abi_version = int(caps.get("syscall_abi", 1))
    raw_text = manifest_path.read_bytes()
    if not 1 <= len(raw_text) <= 255 or b"\0" in raw_text:
        raise ValueError("invalid compat.txt length or NUL byte")
    text = raw_text.decode("ascii")
    req_sdk = req_abi = req_minor = None
    req_arch = None
    req_features = None
    for raw in text.split("\n"):
        line = raw.removesuffix("\r")
        if not line:
            continue
        if "=" not in line:
            raise ValueError("invalid compat.txt")
        key, value = line.split("=", 1)
        if key == "sdk":
            if req_sdk is not None or not re.fullmatch(r"[0-9]+", value) or not 0 < int(value) <= 0xffffffff:
                raise ValueError("invalid compat.txt")
            req_sdk = int(value)
        elif key == "abi":
            if req_abi is not None or not re.fullmatch(r"[0-9]+", value) or not 0 < int(value) <= 0xffffffff:
                raise ValueError("invalid compat.txt")
            req_abi = int(value)
        elif key == "abi_minor":
            if req_minor is not None or not re.fullmatch(r"[0-9]+", value) or not 0 <= int(value) <= 0xffffffff:
                raise ValueError("invalid compat.txt")
            req_minor = int(value)
        elif key == "arch":
            aliases = {"any": "any", "aarch64": "aarch64", "arm64": "aarch64",
                       "x86_64": "x86_64", "amd64": "x86_64",
                       "riscv64": "riscv64", "rv64": "riscv64"}
            if req_arch is not None or value not in aliases:
                raise ValueError("invalid compat.txt")
            req_arch = aliases[value]
        elif key == "requires":
            if req_features is not None or not 0 < len(value) < 192:
                raise ValueError("invalid compat.txt")
            tokens = value.split(",")
            if any(not re.fullmatch(r"[a-z0-9][a-z0-9_]{0,38}", tok) for tok in tokens):
                raise ValueError("invalid compat.txt")
            req_features = tokens
        else:
            raise ValueError("invalid compat.txt")
    if req_sdk is not None and req_sdk > sdk_version:
        raise ValueError(f"requires sdk={req_sdk} (supported <={sdk_version})")
    if req_abi is not None and req_abi > abi_version:
        raise ValueError(f"requires abi={req_abi} (supported <={abi_version})")
    minor = int(caps.get("syscall_abi_minor", 0))
    if req_minor is not None and (req_abi != abi_version or req_minor > minor):
        raise ValueError(f"requires abi_minor={req_minor} (supported <={minor})")
    if req_arch is not None and req_arch != "any" and req_arch != target:
        raise ValueError(f"requires arch={req_arch} (host {target})")
    for token in req_features or ():
        if token not in supported:
            raise ValueError(f"missing capability {token}")


def caps_command(argv):
    parser = argparse.ArgumentParser(prog="build.py caps", description="Print versioned SDK capabilities.")
    parser.add_argument("--target", choices=FLAGS)
    args = parser.parse_args(argv)
    data = load_capabilities()
    if args.target:
        entry = {"schema": data["schema"], "sdk_version": data.get("sdk_version", 1),
                 "syscall_abi": data.get("syscall_abi", 1),
                 "syscall_abi_minor": data.get("syscall_abi_minor", 0), "target": args.target,
                 **data["targets"][args.target]}
        print(json.dumps(entry, indent=2))
    else:
        print(json.dumps(data, indent=2))


def symbolize(argv):
    parser = argparse.ArgumentParser(prog="build.py symbolize")
    parser.add_argument("elf", type=Path)
    parser.add_argument("address", type=lambda value: int(value, 0))
    parser.add_argument("--addr2line", type=Path, required=True)
    parser.add_argument("--build-id", required=True)
    args = parser.parse_args(argv)
    digest = hashlib.sha256(args.elf.read_bytes()).hexdigest()
    if digest != args.build_id:
        parser.exit(1, "Debug ELF build ID mismatch.\n")
    if not 0 <= args.address < 2**64:
        parser.error("Address outside ELF64 range")
    result = subprocess.check_output([args.addr2line, "-f", "-e", args.elf, hex(args.address)], text=True)
    if "??" in result:
        parser.exit(1, "Address has no matching source line.\n")
    print(result, end="")


def meson_cross(argv):
    parser = argparse.ArgumentParser(prog="build.py meson-cross")
    parser.add_argument("--target", choices=FLAGS, required=True)
    parser.add_argument("--cc", type=Path, required=True)
    parser.add_argument("--ar", type=Path, required=True)
    parser.add_argument("--strip", type=Path, help="Target strip executable")
    parser.add_argument("-o", type=Path, required=True)
    args = parser.parse_args(argv)
    cc = args.cc.resolve(strict=True)
    ar = args.ar.resolve(strict=True)
    target = SDK / "targets" / args.target
    arm = args.target == "aarch64"
    def strings(values):
        return "[" + ", ".join(repr(str(value).replace("\\", "/")) for value in values) + "]"
    compile_flags = [*FLAGS[args.target], "-ffreestanding", "-fno-builtin", "-fno-pie",
                     "-fno-pic", "-fno-stack-protector", "-ffunction-sections", "-fdata-sections",
                     "-D__OUROS__=1", f"-I{SDK.as_posix()}/include"]
    link_flags = [*FLAGS[args.target], "-nostdlib", "-Wl,--gc-sections,--build-id=none,-z,max-page-size=4096,-u,_start",
                  "-T", target / "user.ld"]
    if not arm:
        link_flags += ["-fuse-ld=lld", f"-B{cc.parent.as_posix()}"]
    if arm:
        link_flags += [target / "crt0.o"]
    link_flags += [target / "libuos.a"]
    if arm:
        link_flags += ["-lgcc"]
    strip = f"strip = {strings([args.strip.resolve(strict=True)])}\n" if args.strip else ""
    content = ("[binaries]\n"
               f"c = {strings([cc])}\nar = {strings([ar])}\n"
               f"{strip}"
               "[host_machine]\nsystem = 'ouros'\n"
               f"cpu_family = '{args.target}'\ncpu = '{args.target}'\nendian = 'little'\n"
               "[properties]\nneeds_exe_wrapper = true\n"
               "[built-in options]\n"
               f"c_args = {strings(compile_flags)}\nc_link_args = {strings(link_flags)}\n")
    args.o.write_text(content, encoding="utf-8")


def run_guest(argv):
    parser = argparse.ArgumentParser(prog="build.py run", description="Boot an OurOS QEMU disk with an interactive serial console.")
    parser.add_argument("--target", choices=FLAGS, required=True)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True, help="Prepared boot disk containing the application")
    args = parser.parse_args(argv)
    qemu = args.qemu.resolve(strict=True)
    kernel = args.kernel.resolve(strict=True)
    disk = args.disk.resolve(strict=True)
    command = [qemu, "-display", "none", "-monitor", "none", "-serial", "stdio",
               "-m", "256M", "-smp", "2", "-kernel", kernel,
               "-drive", f"file={disk},if=none,format=raw,id=boot,snapshot=on"]
    if args.target == "aarch64":
        command += ["-machine", "virt-9.2,virtualization=on,secure=off", "-cpu", "cortex-a76",
                    "-append", "ouros.startup=monitor ouros.bootslot=auto",
                    "-device", "qemu-xhci,id=xhci,p3=0", "-device", "usb-storage,bus=xhci.0,drive=boot"]
    elif args.target == "riscv64":
        command += ["-machine", "virt", "-cpu", "rv64,h=false", "-global", "virtio-mmio.force-legacy=false",
                    "-device", "virtio-blk-device,drive=boot"]
    else:
        command += ["-machine", "pc,accel=tcg", "-cpu", "qemu64",
                    "-device", "virtio-blk-pci,drive=boot,disable-modern=on,vectors=0",
                    "-device", "isa-debug-exit,iobase=0xf4,iosize=4"]
    status = subprocess.run(command).returncode
    if args.target == "x86_64" and status == 33:
        status = 0
    raise SystemExit(status)


def main():
    if sys.argv[1:2] == ["init"]:
        init_project(sys.argv[2:])
        return
    if sys.argv[1:2] == ["caps"]:
        caps_command(sys.argv[2:])
        return
    if sys.argv[1:2] == ["symbolize"]:
        symbolize(sys.argv[2:])
        return
    if sys.argv[1:2] == ["meson-cross"]:
        meson_cross(sys.argv[2:])
        return
    if sys.argv[1:2] == ["run"]:
        run_guest(sys.argv[2:])
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=FLAGS, required=True)
    parser.add_argument("--cc", type=Path, required=True)
    parser.add_argument("--posix", action="store_true", help="Use the target POSIX main(argc, argv) profile")
    parser.add_argument("--shared", action="store_true", help="Link a native executable against the shared runtime")
    parser.add_argument("--cxx", action="store_true", help="Build a freestanding C++17 application with a C++ compiler")
    parser.add_argument("--debug", action="store_true", help="Retain DWARF and print the ELF SHA-256 build ID")
    parser.add_argument("--size", action="store_true", help="Optimize aggressively for size (-Oz)")
    parser.add_argument("--check-compat", type=Path, help="Validate an app compat.txt against target capabilities")
    parser.add_argument("-I", dest="include", action="append", default=[])
    parser.add_argument("-D", dest="define", action="append", default=[])
    parser.add_argument("-o", type=Path, required=True)
    parser.add_argument("source", nargs="+", type=Path)
    args = parser.parse_args()
    if args.check_compat:
        try:
            check_compat(args.check_compat, args.target)
        except (OSError, ValueError) as error:
            parser.exit(1, f"Compatibility check failed: {error}\n")
    arm = args.target == "aarch64"
    if args.shared and args.posix:
        parser.error("The POSIX profile currently requires static linking")
    if args.cxx and args.posix:
        parser.error("The C++ profile uses the native app_main entry point")
    cc = args.cc.resolve(strict=True)
    target = SDK / "targets" / args.target
    target_flags = [flag for flag in FLAGS[args.target] if not (args.shared and flag=="-mcmodel=large")]
    language = ["-std=c++17", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics",
                "-fno-use-cxa-atexit"] if args.cxx else ["-std=c11", "-Werror=implicit-function-declaration"]
    command = [cc, *target_flags, *language, "-Oz" if args.size else "-Os", "-ffreestanding", "-fno-builtin",
               *(["-fPIC"] if args.shared else ["-fno-pic", "-fno-pie"]),
               "-fno-stack-protector", "-ffunction-sections",
               "-fdata-sections", "-nostdlib", "-D__OUROS__=1",
               f"-I{SDK / 'include'}"]
    if args.posix:
        command += [f"-I{SDK / 'include/posix'}"]
    if not arm:
        command += ["-fuse-ld=lld", f"-B{cc.parent}"]
    command += [f"-I{x}" for x in args.include] + [f"-D{x}" for x in args.define]
    linker_script = target / ("user-dynamic.ld" if args.shared else "user.ld")
    command += ["-Wl,--gc-sections,--build-id=none,-z,max-page-size=4096,-u,_start" + ("" if args.debug else ",-s"),
                "-T", linker_script, "-o", args.o, *args.source]
    if args.debug:
        command += ["-g", "-fno-omit-frame-pointer"]
    if arm or args.shared:
        command += [target / ("start-dynamic.o" if args.shared and arm else "crt0.o")]
    if args.posix:
        command += ["-Wl,-u,app_main", target / "libposix.a"]
    if args.shared:
        if arm:
            command += ["-pie", "-Wl,--dynamic-linker=/boot/LD-OUROS.SO,--hash-style=sysv,-z,now",
                        target / "LIBC.SO"]
        else:
            command += ["-Wl,-pie,--no-dynamic-linker,--hash-style=sysv,-Bdynamic,-z,norelro",
                        target / "libuos.so"]
    else:
        command += [target / "libuos.a"]
    if arm:
        command += ["-lgcc"]
    subprocess.run(command, check=True)
    if args.debug:
        print("Build ID=" + hashlib.sha256(args.o.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
