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
    req_sdk = req_abi = None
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
                 "syscall_abi": data.get("syscall_abi", 1), "target": args.target,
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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=FLAGS, required=True)
    parser.add_argument("--cc", type=Path, required=True)
    parser.add_argument("--posix", action="store_true", help="Use the target POSIX main(argc, argv) profile")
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
    cc = args.cc.resolve(strict=True)
    target = SDK / "targets" / args.target
    command = [cc, *FLAGS[args.target], "-std=c11", "-Oz" if args.size else "-Os", "-ffreestanding", "-fno-builtin",
               "-fno-pic", "-fno-pie", "-fno-stack-protector", "-ffunction-sections",
               "-fdata-sections", "-nostdlib", "-D__OUROS__=1",
               f"-I{SDK / 'include'}", "-Werror=implicit-function-declaration"]
    if args.posix:
        command += [f"-I{SDK / 'include/posix'}"]
    if not arm:
        command += ["-fuse-ld=lld", f"-B{cc.parent}"]
    command += [f"-I{x}" for x in args.include] + [f"-D{x}" for x in args.define]
    command += ["-Wl,--gc-sections,--build-id=none,-z,max-page-size=4096,-u,_start" + ("" if args.debug else ",-s"),
                "-T", target / "user.ld", "-o", args.o, *args.source]
    if args.debug:
        command += ["-g", "-fno-omit-frame-pointer"]
    if arm:
        command += [target / "crt0.o"]
    if args.posix:
        command += ["-Wl,-u,app_main", target / "libposix.a"]
    command += [target / "libuos.a"]
    if arm:
        command += ["-lgcc"]
    subprocess.run(command, check=True)
    if args.debug:
        print("Build ID=" + hashlib.sha256(args.o.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
