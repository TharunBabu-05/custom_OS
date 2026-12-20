"""Wrap the position-independent QEMU ACPI handoff and kernel in an AArch64 EFI application."""
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
TOOLS = sorted((ROOT / ".dist").glob("arm-gnu-toolchain-*/bin"))[0]
OUT = ROOT / "build" / "uefi"
ESP = OUT / "esp" / "EFI" / "BOOT"


def tool(name, *args):
    subprocess.run([TOOLS / f"aarch64-none-elf-{name}.exe", *args], cwd=ROOT, check=True)


def align(n, boundary):
    return (n + boundary - 1) & -boundary


def wrap(code, data, data_va):
    code_size = align(len(code), 512)
    data_size = align(len(data), 512)
    reloc_va = align(data_va + len(data), 4096)
    header = bytearray(512)
    header[:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, 0x80)
    header[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", header, 0x84, 0xAA64, 3, 0, 0, 0, 240, 0x022)
    opt = 0x98
    struct.pack_into("<H", header, opt, 0x20B)
    struct.pack_into("<IIIIIQII", header, opt + 4, code_size, data_size + 512, 0, 4096, 4096, 0, 4096, 512)
    struct.pack_into("<II", header, opt + 56, reloc_va + 4096, 1024)
    struct.pack_into("<H", header, opt + 68, 10)
    struct.pack_into("<I", header, opt + 108, 16)
    struct.pack_into("<II", header, opt + 112 + 5 * 8, reloc_va, 12)
    header.extend(bytes(512))
    struct.pack_into("<8sIIIIIIHHI", header, opt + 240,
                     b".text", len(code), 4096, code_size, 1024, 0, 0, 0, 0, 0x60000020)
    struct.pack_into("<8sIIIIIIHHI", header, opt + 280,
                     b".data", len(data), data_va, data_size, 1024 + code_size, 0, 0, 0, 0, 0xC0000040)
    struct.pack_into("<8sIIIIIIHHI", header, opt + 320,
                     b".reloc", 12, reloc_va, 512, 1024 + code_size + data_size, 0, 0, 0, 0, 0x42000040)
    reloc = struct.pack("<IIHH", 4096, 12, 0, 0)
    return header + code.ljust(code_size, b"\0") + data.ljust(data_size, b"\0") + reloc.ljust(512, b"\0")


def main():
    kernel = ROOT / "build" / "handoff-test" / "kernel.bin"
    if not kernel.is_file() or kernel.read_bytes()[56:60] != b"ARMd":
        raise SystemExit("Build the handoff-test kernel with scripts/build.ps1 first.")
    ESP.mkdir(parents=True, exist_ok=True)
    elf, code, data = (OUT / name for name in ("uefi.elf", "uefi-text.bin", "uefi-data.bin"))
    tool("gcc", "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
         "-fpie", "-fno-stack-protector", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
         "-mgeneral-regs-only", "-nostdlib", "-Iinclude", "-Wl,-T,linker/uefi.ld,--build-id=none",
         "arch/aarch64/boot/uefi_entry.S", "arch/aarch64/boot/uefi.c",
         "kernel/memory/acpi.c", "lib/uefi_loader.c", "-o", elf)
    tool("objcopy", "-j", ".text", "-O", "binary", elf, code)
    tool("objcopy", "-j", ".data", "-O", "binary", elf, data)
    text = code.read_bytes()
    dest = ESP / "BOOTAA64.EFI"
    dest.write_bytes(wrap(text, data.read_bytes(), align(4096 + len(text), 4096)))
    print(dest.relative_to(ROOT))


if __name__ == "__main__":
    main()
