# OurOS on QEMU RV64

The QEMU `virt` target boots in supervisor mode through OpenSBI. It uses
Sv39, SBI timers, NS16550 UART, PLIC, and a VirtIO-MMIO block device.
The guest runs the same shell and hello application sources as
AArch64, linked as static RISC-V ELF64 executables. Its `libuos.a` contains
RV64 startup, the ecall stub, memory routines, and argument parsing.

RV64 boots the shared process, syscall and VFS core. The boot hart
runs the scheduler broker and services syscalls, page faults, pipe
wakeups and cleanup. A secondary hart runs preemptible U-mode slices when
available. Sv39 user mappings and SBI TLB invalidations isolate
applications. `FORKCHK.ELF` checks the fork return context, stack and
ELF data isolation, cross-page syscall writes and PID namespaces.

The disk exposes read-only `/boot` and persistent OurFS v5 or v7
`/data`. A pending v7 journal requires a writable transport for replay.
On writable v7, pipeline output streams to an unnamed inode and is
published after every stage succeeds. A failed or timed-out pipeline
discards the staging inode. Writable mount reaps abandoned staging
inodes after power loss. The runtime test checks the full contents of a
1 MiB stream after failed and timed-out appends and after reboot.

The VirtIO-MMIO Ethernet driver handles PLIC interrupts. The shared
network worker services ARP, ICMP, IPv4 UDP and TCP at `192.0.2.2/24`.
The shell can poll a mix of files, pipes and numbered sockets.
`HTTPGET.ELF` supports HTTP and TLS 1.3 with a caller-provided root
certificate. QEMU supplies entropy through VirtIO RNG and UTC through
its Goldfish RTC. `TCPSRV.ELF` serves a TCP echo from user mode.

The shared ELF loader supports static executables, interpreter-free
PIEs and a bounded dependency graph under `/boot/lib`. It rejects
dependency cycles, wrong-architecture libraries and unsupported
relocations. Clients share read-only dependency pages and have private
writable data.
[RISC-V ELF relocation definitions](https://riscv-non-isa.github.io/riscv-elf-psabi-doc/#relocations)

With `-cpu rv64,h=true`, `/dev/ourhv` exposes the RV64 hypervisor
through the shared descriptor table. The QEMU suite exercises
Sv39x4 isolation, VS-mode and VU-mode entry, concurrent virtual harts,
and a four-hart checkpoint with VirtIO block and console state.
`RVHV.ELF` reports that the device is unavailable when the H extension
is disabled.
[RISC-V privileged architecture](https://docs.riscv.org/reference/isa/_attachments/riscv-privileged.pdf#page=177)

## Build and boot

```powershell
& scripts/build-riscv64.ps1 -Test
$rv = 'build/riscv64-virt'
python scripts/test-riscv64-network.py .dist/qemu/qemu-system-riscv64.exe "$rv/OurOS-QEMU-RV64.img" $rv
& .dist/qemu/qemu-system-riscv64.exe -machine virt -smp 2 -m 128M -nographic `
    -kernel "$rv/OurOS-QEMU-RV64.img" -global virtio-mmio.force-legacy=false `
    -drive "if=none,id=boot,file=$rv/OurOS-QEMU-RV64-root.img,format=raw" `
    -device virtio-blk-device,drive=boot -device virtio-rng-device
```

The release checks boot the ELF kernel through OpenSBI with two harts
and the flat image with one and two harts. They check PLIC and timer
delivery, live mapping invalidation, shell and child execution, library
isolation, interrupted pipeline rollback and durable v7 state with offline
`fsck-v7`. The Wasm checks cover traps, file I/O, JIT sealing and the
existing interpreter and JIT benchmarks. The network suite checks IPv4
wire traffic, TCP echo, connection refusal, HTTP and HTTPS bodies,
and certificate hostname rejection.
Use `scripts/test-release-package.py target riscv64` to qualify a
packaged image under `build/`.

The [verified shared-runtime ZIP](../image_files/OurOS-QEMU-RV64-shared-runtime.zip)
also includes `OurOS-QEMU-RV64-v7.img`, an alternate boot disk with a fresh
writable v7 `/data` partition. Both disks contain the shared library.

## Secondary runtime qualification

`RVMAP.ELF` verifies shared anonymous pages across fork and private COW,
plus the process-local PI lock acquire, duplicate-acquire and release
contract. The packaged release exercises this probe, `RVSMP.ELF` pipeline
coordination and budget expiry, and mixed TCP, pipe and file descriptor readiness and lifetime. The v7
runtime suite independently checks numbered storage descriptors and replay.
File-backed shared mappings and cross-process blocking futex/PI contention
remain unsupported by this runtime profile.
