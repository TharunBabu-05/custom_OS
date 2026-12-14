# OurOS host SDK version 1

The SDK contains public headers, static runtimes, and ELF linker scripts.
Extract it into an empty directory. Supply Arm GNU Tools for AArch64 or
Clang and LLD from the same installation for RV64 and x86_64.

```powershell
python build.py --target aarch64 --cc C:/toolchains/arm/bin/aarch64-none-elf-gcc.exe -o SAMPLE.ELF sample.c
python build.py --target riscv64 --cc C:/toolchains/llvm/bin/clang.exe -o SAMPLE.ELF sample.c
python build.py --target x86_64 --cc C:/toolchains/llvm/bin/clang.exe -o SAMPLE.ELF sample.c
```

Each target runs the same source using the native `app_main` entry point.
On AArch64, `--posix` enables `main(argc, argv)`, the partial POSIX headers,
and `libposix.a`. RV64 and x86_64 expose their native OurOS runtime and
supported syscalls. The SDK contains no compiler. The `sdk.json` manifest
records the ABI version, builder revision, and SHA-256 of every payload.
