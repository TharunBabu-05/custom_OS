# OurOS on QEMU RV64

The QEMU `virt` target boots in supervisor mode through OpenSBI. It uses
Sv39, SBI timers, NS16550 UART, PLIC, and a read-only VirtIO-MMIO block
device. The guest runs the same shell and hello application sources as
AArch64, linked as static RISC-V ELF64 executables. Its `libuos.a` contains
RV64 startup, the ecall stub, memory routines, and argument parsing.

The RV64 runtime links the shared buddy allocator, slab heap, RAMFS, FAT32
and block layers, ELF segment checks, and argument validator. It provides
console input and output, directory listing, file reads, a one-page
application allocation, time-limited child execution, and a bounded
eager-copy fork. `FORKCHK.ELF` checks the fork return context, independent
writable data and stack, and syscall buffer permissions on RV64.

The interactive runtime runs on the boot hart. Its process and namespace
support covers the tested shell workflow. The full kernel monitor, general
VFS and process manager, persistent `/data`, and concurrent scheduling of
shell-launched processes remain part of the RV64 port. The optional boot
self-tests exercise PLIC receive, SBI timer delivery, and a two-hart slice
using the shared scheduler queue before starting the shell.

## Build and boot

```powershell
& scripts/build-riscv64.ps1 -Test
$rv = 'build/riscv64-virt'
& .dist/qemu/qemu-system-riscv64.exe -machine virt -smp 2 -m 128M -nographic `
    -kernel "$rv/OurOS-QEMU-RV64.img" -global virtio-mmio.force-legacy=false `
    -drive "if=none,id=boot,file=$rv/OurOS-QEMU-RV64-root.img,format=raw,readonly=on" `
    -device virtio-blk-device,drive=boot
```

The QEMU tests boot both the kernel ELF and flat image, exercise the disk
shell and child processes, check a timer-driven timeout, and check allocator
cleanup. Add `-Archive` to the build command to produce
`image_files/OurOS-QEMU-RV64.zip`. It contains both kernel formats and the
boot disk. The build verifies the archived payloads before removing the
generated raw images.
