# OurOS on QEMU RV64

The QEMU `virt` target boots in supervisor mode through OpenSBI. It uses
Sv39, SBI timers, NS16550 UART, PLIC, and a VirtIO-MMIO block device.
The guest runs the same shell and hello application sources as
AArch64, linked as static RISC-V ELF64 executables. Its `libuos.a` contains
RV64 startup, the ecall stub, memory routines, and argument parsing.

The RV64 runtime links the shared buddy allocator, slab heap, RAMFS, FAT32
and block layers, ELF segment checks, and argument validator. It provides
console input and output, directory listing, file reads, anonymous mappings,
time-limited child execution, and bounded copy-on-write fork. Fork shares
the resident pages and protects writable mappings until a store fault or
kernel write needs a private page. A page with one remaining owner can
become writable without copying. The boot hart owns the runtime page tables.
`FORKCHK.ELF` checks the fork return context, stack and ELF data isolation,
cross-page syscall writes, protection changes after fork, repeated unmapping,
and nested fork refusal. The boot tests also check the allocator baseline
and outstanding page references after shell exit.

The interactive shell runs on the boot hart. Foreground children can run
preemptible U-mode slices on the secondary hart. A pipeline can execute
stages on both harts at the same time. The boot hart handles syscalls,
page faults, pipe wakeups, and process cleanup. With one hart, it also
runs all U-mode slices. The disk exposes read-only
`/boot` and persistent v5 `/data` with create, rename, delete, and sync when
the device offers writes and flush. The VirtIO-MMIO Ethernet driver handles
PLIC receive interrupts and provides ARP, ICMP echo, connected EL0 IPv4
UDP, and TCP at `192.0.2.2/24`. TCP supports connect, listen, accept, numbered
descriptors, write half-close, and level-triggered readiness waits.
`HTTPGET.ELF` supports HTTP and TLS 1.3 with a caller-provided root certificate.
The QEMU fixture supplies entropy through VirtIO RNG and UTC through the
Goldfish RTC. `TCPSRV.ELF` serves a TCP echo from EL0.

The shell resolves commands in `/boot` and runs pipelines of up to seven
stages. The scheduler rotates the secondary-hart assignment and resumes
stages when their 4 KiB pipe becomes readable or writable. All
stages share a deadline. Input redirection reads a regular file and output
redirection publishes to writable `/data` after a successful run. The v5
file-size limit applies to redirected output. QEMU checks a 48 KiB stream
byte for byte, tests early pipe closure, and checks `<`, `>` and `>>` across
a reboot. The loader accepts static PIE with `R_RISCV_RELATIVE` relocations
at a fixed load address. Namespaces, the full monitor, randomized PIE
placement, and dynamic shared-library loading remain open.
The optional boot self-tests exercise PLIC receive, SBI timer delivery, a two-hart slice using the shared scheduler queue, and `H`-extension checks before starting the shell. When `rv_hv_probe()` detects the `H` extension (`-cpu rv64,h=true`), the boot self-tests set `hgatp` to an Sv39x4 root, verify VS-mode execution, isolated stage-2 load/store faults (`htval`), VU-mode EL0 isolation with a stage-1 `vsatp` root and `hedeleg` trap delegation, and concurrent two-hart VS ping-pong plus SBI IPI/HSM stops across both physical harts before restoring host CSR state.

At runtime, `/dev/ourhv` exposes `UOS_IOCTL_HV` to EL0 (`RVHV.ELF`) for up to two PMM-backed VMs (`HV_CREATE`, `HV_MAP`, `HV_READ`/`HV_WRITE`, `HV_GET_REGS`/`HV_SET_REGS`, `HV_RUN`, `HV_ROUND`, `HV_EVENT`, `HV_CONSOLE_IN`/`HV_CONSOLE_OUT`). Each VM runs up to two vCPUs across physical harts (`hart 0` and the persistent `hart 1` worker) or dual VMs in parallel under `HV_ROUND`, emulating SBI `Base`, `TIME`, `IPI`, `HSM`, `SRST`, `DBCN`, `PUTCHAR`/`GETCHAR`, `hstatus.VTW` `wfi` yields, and stage-2 `hgatp` faults. `/boot/RVGUEST.BIN` provides an interactive VS-mode shell supporting dual-hart atomic `cpusmp`, virtual timer `timer` (`VSTIP`), hardware `VU`-mode stage-1 user execution (`el0` and interactive `vu TEXT`), and `fault` isolation. When `-cpu rv64,h=false` is active, `/dev/ourhv` cleanly reports unavailable without faulting. [RISC-V privileged architecture](https://docs.riscv.org/reference/isa/_attachments/riscv-privileged.pdf#page=177)

## Build and boot

```powershell
& scripts/build-riscv64.ps1 -Test
$rv = 'build/riscv64-virt'
python scripts/test-riscv64-network.py .dist/qemu/qemu-system-riscv64.exe "$rv/OurOS-QEMU-RV64.img" $rv
& .dist/qemu/qemu-system-riscv64.exe -machine virt -smp 2 -m 128M -nographic `
    -kernel "$rv/OurOS-QEMU-RV64.img" -global virtio-mmio.force-legacy=false `
    -drive "if=none,id=boot,file=$rv/OurOS-QEMU-RV64-root.img,format=raw" `
    -device virtio-blk-device,drive=boot
```

The QEMU tests boot the kernel ELF (`-cpu rv64,h=true`) with two harts and
the flat image (`-cpu rv64,h=false`) with one and two harts. They exercise the disk
shell and child processes, verify concurrent multi-hart `H`-extension VMs, VU-mode EL0 guests, and interactive `RVHV.ELF boot /boot/RVGUEST.BIN` sessions (alongside clean `h=false` unavailability), check a timer-driven timeout and allocator
cleanup, reject a static PIE with a relocation outside the image range,
and verify persistent data across boots. They check ARP, ICMP, UDP checksums,
TCP loopback, and socket readiness. The network suite also checks TCP echo
and failed connections to a closed port through QEMU's user-mode network, HTTP and HTTPS
response bodies, and certificate hostname rejection. `RV64` also supports
per-process `f0`-`f31`/`fcsr` floating-point
save/restore, dynamic multi-page `mmap`/`munmap`/`mprotect` with one-way
`UOS_MAP_JIT` W^X sealing (`JITWX.ELF`), and `UWASM.ELF` with a native `RV64`
`i32` JIT emitter (`--jit` / `--profile`, `QTESTJOP.BIN`, `QTESTJIT.BIN`, and
`/data` Wasm I/O). Add `-Archive` to the build command to produce
`image_files/OurOS-QEMU-RV64.zip`. It contains both kernel formats and the
boot disk. The build verifies the archived payloads before removing the
generated raw images.
