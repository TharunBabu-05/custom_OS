"""Build an ELF from a released OurOS SDK and an external cross-compiler."""
import argparse
from pathlib import Path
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


def main():
    if sys.argv[1:2] == ["init"]:
        init_project(sys.argv[2:])
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=FLAGS, required=True)
    parser.add_argument("--cc", type=Path, required=True)
    parser.add_argument("--posix", action="store_true", help="Use AArch64 POSIX main(argc, argv)")
    parser.add_argument("-I", dest="include", action="append", default=[])
    parser.add_argument("-D", dest="define", action="append", default=[])
    parser.add_argument("-o", type=Path, required=True)
    parser.add_argument("source", nargs="+", type=Path)
    args = parser.parse_args()
    arm = args.target == "aarch64"
    if args.posix and not arm:
        parser.error("The POSIX library is provided for AArch64")
    cc = args.cc.resolve(strict=True)
    target = SDK / "targets" / args.target
    command = [cc, *FLAGS[args.target], "-std=c11", "-Os", "-ffreestanding", "-fno-builtin",
               "-fno-pic", "-fno-pie", "-fno-stack-protector", "-ffunction-sections",
               "-fdata-sections", "-nostdlib", "-D__OUROS__=1",
               f"-I{SDK / 'include'}", "-Werror=implicit-function-declaration"]
    if args.posix:
        command += [f"-I{SDK / 'include/posix'}"]
    if not arm:
        command += ["-fuse-ld=lld", f"-B{cc.parent}"]
    command += [f"-I{x}" for x in args.include] + [f"-D{x}" for x in args.define]
    command += ["-Wl,--gc-sections,--build-id=none,-z,max-page-size=4096,-u,_start,-s",
                "-T", target / "user.ld", "-o", args.o, *args.source]
    if arm:
        command += [target / "crt0.o"]
    if args.posix:
        command += [target / "libposix.a"]
    command += [target / "libuos.a"]
    if arm:
        command += ["-lgcc"]
    subprocess.run(command, check=True)


if __name__ == "__main__":
    main()
