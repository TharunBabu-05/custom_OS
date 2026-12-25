"""Check that the shared kernel core uses the CPU only through include/arch.h.

ADR 0007 stage 2. The shared core is kernel/process, kernel/syscall,
kernel/scheduler and the in-kernel tests in kernel/ktest. This check

1. compiles every core source for x86-64 against the stub architecture
   (-DOUROS_ARCH_STUB, include/arch_stub.h), once for the QEMU build and once
   for the Pi 5 build. Inline assembly or a direct frame field fails here;
2. links the core objects with tests/arch_stub.c and fails if anything that
   the AArch64 layer defines is still unresolved, so every architecture call
   is one that arch.h lists;
3. checks that the stub defines exactly the operations arch.h lists and
   that the AArch64 layer defines all of them;
4. compiles the core for RV64 and x86-64 with their real inline interfaces
   (include/arch_riscv64.h and include/arch_x86_64.h, tasks 557 and 558)
   and links each with the out-of-line stub, so the shared core builds for
   all three ISAs behind OUROS_ARCH_RISCV64 and OUROS_ARCH_X86_64.

The AArch64 layer is every kernel source under arch/aarch64 that
scripts/kernel-sources.psd1 lists, the boot entries, the board files and
the drivers that exist only on Arm: the generic timer, the PL011 UART and
the interrupt controllers. Separate programs such as the UEFI loader are
not part of it.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ["kernel/process", "kernel/syscall", "kernel/scheduler", "kernel/ktest"]
ARCH_ENTRIES = ["arch/aarch64/boot/start.S", "arch/aarch64/boot/firmware.S"]
ARCH_DRIVERS = ["drivers/timer/arch_timer.c", "drivers/uart/pl011.c", "drivers/irq/gic.c", "drivers/irq/gic_dt.c",
                "drivers/irq/bcm2836_irq.c"]
CONFIGS = {"qemu": [], "pi5": ["-DOUROS_PI5=1"]}
PORTS = {
    "rv64": (["--target=riscv64-unknown-elf", "-march=rv64imac", "-mabi=lp64", "-mcmodel=medany",
              "-DOUROS_ARCH_RISCV64"], "elf64lriscv"),
    "x86_64": (["--target=x86_64-unknown-none-elf", "-mcmodel=large", "-mno-sse", "-mno-red-zone",
                "-DOUROS_ARCH_X86_64"], "elf_x86_64"),
}
COMMON = ["-std=c11", "-O1", "-ffreestanding", "-fno-builtin", "-fno-pic", "-fno-stack-protector", "-w",
          "-DOUROS_SELFTESTS", "-DOUROS_KERNEL_EXEC_VERIFY", "-Iinclude"]


def tool(explicit, names, near=None):
    """The first existing tool: explicit, next to near, then on PATH."""
    if explicit:
        return explicit
    suffix = ".exe" if os.name == "nt" else ""
    for name in names:
        if near:
            candidate = Path(near).parent / f"{name}{suffix}"
            if candidate.exists():
                return str(candidate)
        found = shutil.which(name)
        if found:
            return found
    sys.exit(f"FAIL: cannot find {' or '.join(names)}")


def newlib_include():
    """Headers of the pinned Arm GNU toolchain, whose newlib string.h the kernel uses."""
    roots = []
    if os.environ.get("OUROS_ARM_BIN"):
        roots.append(Path(os.environ["OUROS_ARM_BIN"]).parent)
    roots += sorted((ROOT / ".dist").glob("arm-gnu-toolchain-*aarch64-none-elf")) + [ROOT / ".dist/arm-toolchain"]
    for root in roots:
        include = root / "aarch64-none-elf/include"
        if (include / "string.h").exists():
            return str(include)
    sys.exit("FAIL: cannot find the Arm GNU toolchain headers; install the pinned toolchain or set OUROS_ARM_BIN")


def interface_names():
    text = (ROOT / "include/arch.h").read_text(encoding="utf-8")
    block = re.search(r"arch-interface: begin(.*?)arch-interface: end", text, re.S)
    if not block:
        sys.exit("FAIL: include/arch.h has no arch-interface block")
    names = set()
    for line in block.group(1).split("\n"):
        line = re.sub(r"\([^)]*\)", " ", line.lstrip(" *"))
        if ":" in line:
            line = line.split(":", 1)[1]
        names.update(word for word in line.split() if re.fullmatch(r"[a-z][a-z0-9_]*", word))
    return names


def run(command, what):
    result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    if result.returncode:
        sys.exit(f"FAIL: {what}\n{result.stdout}{result.stderr}")
    return result.stdout


def symbols(nm, objects, undefined):
    flag = "--undefined-only" if undefined else "--defined-only"
    out = run([nm, flag, "--extern-only", "--format=just-symbols", *objects], "llvm-nm")
    return {line.strip() for line in out.split("\n") if line.strip() and not line.endswith(":")}


def arch_sources():
    listed = re.findall(r"'(arch/aarch64/[^']+\.[cS])'", (ROOT / "scripts/kernel-sources.psd1").read_text(encoding="utf-8"))
    boards = sorted(p.relative_to(ROOT).as_posix() for p in (ROOT / "boards").glob("*/board.c"))
    return sorted(set(listed + ARCH_ENTRIES + boards + ARCH_DRIVERS))


def sources(paths, suffixes):
    found = []
    for path in paths:
        full = ROOT / path
        found += [full] if full.is_file() else sorted(p for p in full.rglob("*") if p.suffix in suffixes)
    return [p.relative_to(ROOT).as_posix() for p in found]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--clang", default=os.environ.get("OUROS_CLANG"))
    parser.add_argument("--keep", help="keep the objects in this directory")
    args = parser.parse_args()
    local = ROOT / ".dist/msys-clang/clang64/bin/clang.exe"
    clang = tool(args.clang or (str(local) if local.exists() else None), ["clang"])
    lld, nm = tool(None, ["ld.lld"], clang), tool(None, ["llvm-nm"], clang)
    include = newlib_include()
    work = Path(args.keep) if args.keep else Path(tempfile.mkdtemp(prefix="ouros-arch-"))
    work.mkdir(parents=True, exist_ok=True)
    (work / "ouros-build.h").write_text("#ifndef OUROS_BUILD_H\n#define OUROS_BUILD_H\n#endif\n", encoding="utf-8")
    names = interface_names()
    core = sources(CORE, {".c"})
    stub_flags = ["--target=x86_64-unknown-none-elf", "-mcmodel=large", "-isystem", include, f"-I{work}",
                  "-DOUROS_ARCH_STUB"]

    # The AArch64 layer, compiled for AArch64, defines the real operations.
    arch_objects = []
    for source in arch_sources():
        out = work / ("aarch64-" + source.replace("/", "_") + ".o")
        cpu = [] if source.endswith(".S") else ["-mgeneral-regs-only"]
        run([clang, "--target=aarch64-none-elf", *COMMON, *cpu, "-isystem", include, f"-I{work}", "-c", source,
             "-o", str(out)], f"AArch64 build of {source}")
        arch_objects.append(str(out))
    arch_defined = symbols(nm, arch_objects, False)
    missing = sorted(names - arch_defined)
    if missing:
        sys.exit(f"FAIL: arch.h lists operations the AArch64 layer does not define: {' '.join(missing)}")

    stub = work / "arch_stub.o"
    run([clang, *stub_flags, *COMMON, "-c", "tests/arch_stub.c", "-o", str(stub)], "stub architecture build")
    stub_defined = symbols(nm, [str(stub)], False)
    if stub_defined != names:
        extra, absent = sorted(stub_defined - names), sorted(names - stub_defined)
        sys.exit(f"FAIL: tests/arch_stub.c must define exactly the arch.h operations; "
                 f"missing {' '.join(absent) or '-'}; not listed {' '.join(extra) or '-'}")

    for config, flags in CONFIGS.items():
        objects = []
        for source in core:
            out = work / f"{config}-{source.replace('/', '_')}.o"
            result = subprocess.run([clang, *stub_flags, *COMMON, *flags, "-c", source, "-o", str(out)], cwd=ROOT,
                                    capture_output=True, text=True)
            if result.returncode:
                errors = [line for line in result.stderr.split("\n") if "error" in line][:8]
                sys.exit(f"FAIL: {source} ({config}) does not build against the stub architecture; it depends on "
                         f"AArch64 directly:\n" + "\n".join(errors))
            objects.append(str(out))
        linked = work / f"{config}-core.o"
        run([lld, "-m", "elf_x86_64", "-r", "-o", str(linked), *objects, str(stub)], f"{config} link of the core with the stub")
        leaks = sorted(symbols(nm, [str(linked)], True) & arch_defined)
        if leaks:
            sys.exit(f"FAIL: the core ({config}) calls AArch64 code that arch.h does not list: {' '.join(leaks)}")
    # The same core with the RV64 and x86-64 inline interfaces.
    for port, (flags, emulation) in PORTS.items():
        port_flags = [*flags, "-isystem", include, f"-I{work}"]
        objects = []
        for source in core:
            out = work / f"{port}-{source.replace('/', '_')}.o"
            result = subprocess.run([clang, *port_flags, *COMMON, "-c", source, "-o", str(out)], cwd=ROOT,
                                    capture_output=True, text=True)
            if result.returncode:
                errors = [line for line in result.stderr.split("\n") if "error" in line][:8]
                sys.exit(f"FAIL: {source} does not build for {port} through include/arch_{port.replace('rv64', 'riscv64')}.h:\n"
                         + "\n".join(errors))
            objects.append(str(out))
        stub_port = work / f"{port}-arch_stub.o"
        run([clang, *port_flags, *COMMON, "-c", "tests/arch_stub.c", "-o", str(stub_port)], f"{port} stub build")
        linked = work / f"{port}-core.o"
        run([lld, "-m", emulation, "-r", "-o", str(linked), *objects, str(stub_port)], f"{port} link of the core")
        leaks = sorted(symbols(nm, [str(linked)], True) & arch_defined)
        if leaks:
            sys.exit(f"FAIL: the {port} core calls AArch64 code that arch.h does not list: {' '.join(leaks)}")
    if not args.keep:
        shutil.rmtree(work, ignore_errors=True)
    print(f"PASS: {len(core)} core sources build and link against the stub architecture for QEMU and Pi 5, and "
          f"for RV64 and x86-64 through their arch headers; they use {len(names)} listed architecture operations "
          "and nothing else from arch/aarch64.")


if __name__ == "__main__":
    main()
