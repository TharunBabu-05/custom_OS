"""Build the three QEMU architectures using the shared PowerShell build definitions."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test", action="store_true", help="Run cross-architecture QEMU acceptance")
    parser.add_argument("--arm-bin", type=Path, help="Pinned aarch64-none-elf toolchain bin directory")
    parser.add_argument("--clang", type=Path, help="Path to Clang with LLVM tools")
    args = parser.parse_args()
    shell = shutil.which("pwsh") or (shutil.which("powershell") if os.name == "nt" else None)
    if not shell:
        parser.error("PowerShell 7 (pwsh) is required on Linux/macOS")
    shell_command = [shell, "-NoProfile"]
    if os.name == "nt":
        shell_command.extend(["-ExecutionPolicy", "Bypass"])
    environment = os.environ.copy()
    if args.arm_bin:
        environment["OUROS_ARM_BIN"] = str(args.arm_bin.resolve(strict=True))
    if args.clang:
        environment["OUROS_CLANG"] = str(args.clang.resolve(strict=True))
    elif os.name != "nt":
        clang = shutil.which("clang")
        if not clang:
            parser.error("Clang is required for RV64 and x86_64")
        environment["OUROS_CLANG"] = clang
    for script, options in (("build.ps1", ["-Target", "handoff-test", "-KeepBuildFiles"]),
                            ("build-apps.ps1", []), ("build-riscv64.ps1", []), ("build-x86_64.ps1", [])):
        subprocess.run([*shell_command, "-File", str(ROOT / "scripts" / script), *options],
                       cwd=ROOT, env=environment, check=True)
    apps = ROOT / "build/apps"
    image = ROOT / "build/portable-aarch64.img"
    runpy.run_path(str(ROOT / "scripts/image-riscv64.py"))["write_disk"](
        image, ROOT / "build/riscv64-virt/data-v5.bin", sorted(apps.glob("*.ELF"))+[apps/"LD-OUROS.SO"],
        label=b"OUROSAARCH ", boot_sectors=258048, libraries=[apps/"LIBC.SO"])
    print(f"PASS: portable QEMU boot disk built at {image}")
    if args.test:
        subprocess.run([sys.executable, str(ROOT / "scripts/test-cross-arch.py"), "--image", str(image),
                        "--report", str(ROOT / "build/portable-cross-arch/matrix.md")], cwd=ROOT, check=True)


if __name__ == "__main__":
    main()
