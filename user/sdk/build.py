"""Build an ELF from a released OurOS SDK and an external cross-compiler."""
import argparse
from pathlib import Path
import subprocess

SDK = Path(__file__).resolve().parent
FLAGS = {
    "aarch64": ["-mcpu=cortex-a53"],
    "riscv64": ["--target=riscv64-none-elf", "-march=rv64gc", "-mabi=lp64",
                "-mcmodel=medany", "-mno-relax", "-msmall-data-limit=0"],
    "x86_64": ["--target=x86_64-none-elf", "-mcmodel=large", "-mno-red-zone"],
}


def main():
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
