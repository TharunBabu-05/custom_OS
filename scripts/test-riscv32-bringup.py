"""Build two freestanding RV32 ELFs and qualify an OpenSBI/Sv32 bring-up."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MARKERS = ("console", "Sv32 paging", "illegal instruction trap", "supervisor timer",
           "user access fault", "user ELF ecall")


def run(output, clang):
    output.mkdir(parents=True, exist_ok=False)
    for name, address in (("bringup", "0x80200000"), ("user", "0x80400000")):
        subprocess.run([clang, "--target=riscv32-none-elf", "-march=rv32imac_zicsr_zicntr", "-mabi=ilp32",
                        "-nostdlib", "-fuse-ld=lld", "-Wl,--no-relax,--build-id=none",
                        f"-Wl,-T,arch/riscv32/bringup.ld,--defsym=IMAGE_BASE={address}", ROOT / f"arch/riscv32/{name}.S",
                        "-o", output / f"{name}.elf"], cwd=ROOT, check=True)
    qemu = ROOT / ".dist/qemu/qemu-system-riscv32.exe"
    command = [qemu, "-M", "virt", "-m", "64M", "-smp", "1", "-display", "none",
               "-monitor", "none", "-serial", "stdio", "-kernel", output / "bringup.elf",
               "-device", f"loader,file={output / 'user.elf'}"]
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    except subprocess.TimeoutExpired as error:
        (output / "uart.log").write_bytes(error.stdout or b"")
        raise
    (output / "uart.log").write_bytes(result.stdout)
    lines = result.stdout.decode(errors="replace").splitlines()
    observed = [line.removeprefix("RV32 PASS ") for line in lines if line.startswith("RV32 PASS ")]
    if result.returncode or observed != list(MARKERS):
        raise RuntimeError(f"RV32 bring-up failed: {lines[-12:]}")
    report = {"architecture": "riscv32", "machine": "virt", "firmware": "OpenSBI",
              "checks": observed, "scope": "emulator bring-up only",
              "artifacts": {name: hashlib.sha256((output / name).read_bytes()).hexdigest()
                            for name in ("bringup.elf", "user.elf", "uart.log")}}
    (output / "result.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    print("PASS: RV32 supervisor console, Sv32, trap, timer and separate user ELF.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--clang", type=Path, default=ROOT / ".dist/msys-clang/clang64/bin/clang.exe")
    args = parser.parse_args()
    run(args.output.resolve(), args.clang.resolve())
