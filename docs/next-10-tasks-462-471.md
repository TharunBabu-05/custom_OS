# Tasks 462–471 — Kernel modularization, SMP scaling and architecture parity

This batch starts from ABI v1.1 (`2ca1398`). The RISC-V and x86-64
runtime changes preserve the existing syscall numbers and boot interfaces.
The remaining acceptance work is tracked explicitly below.

| Task | Implementation and acceptance status |
| --- | --- |
| 462 | Implemented. x86-64 process management, syscall dispatch, interrupt handling and console code now have separate translation units and a shared internal header. Existing PCI drivers remain separate. Multiboot, UEFI and Intel-device QEMU checks passed. |
| 463 | Implemented. RV64 process lifecycle and CoW remain in `runtime.c`, with descriptor/VFS and syscall dispatch in separate modules. The ABI probe shares a formatter across architectures. RV64 boot and the three-target shell, exec, fork, pipeline and persistence matrix passed. |
| 464 | Implemented. AArch64 lifecycle, descriptor and package entry-point files are each under 1,000 lines. Image staging, service supervision, polling, local socket passing, I/O rings, package catalogs and trust have focused modules. |
| 465 | Implemented the worker-local credential query using the slice identity snapshot, user-pointer validation and syscall filtering. Existing worker-local stat, descriptor and pipe paths are retained. Worker-I/O, debug lock-order and scheduler checks passed. |
| 466 | Implemented automatic worker startup for the supported serial-shell startup path, with `ouros.smp=off` as an opt-out. QEMU verifies both startup modes and shell teardown, including restored pages and handle counts. Physical Pi 5 startup acceptance remains pending. |
| 467 | Pending. RV64 and x86-64 still require complete PID/mount namespaces, credential enforcement and VM grant/revoke ownership semantics. Cross-architecture NSCHK and POSIXCHK acceptance remains open. |
| 468 | Partial. x86-64 supports entropy-based PIE and library placement using RDRAND when available, and weighted scheduling quanta with policy validation. XLIB and X86SMP passed. Shared run-queue integration, CPU-mask parity and EDF admission and preemption remain open. |
| 469 | Partial. OVMF PC and Q35 verify the GOP geometry, shared framebuffer renderer, live console output and scroll readback. UEFI PS/2 keyboard input reaches the shell. USB keyboard support and physical PC acceptance remain open. |
| 470 | Pending. RV64 H-extension guest checkpoint/restore, VirtIO block/console guest devices and concurrent four-hart guest scheduling still require implementation and acceptance. |
| 471 | Implemented. `SYSTEM_STATS` with `UOS_STATS_ABI_CAPS` reports the running kernel architecture, ABI major/minor and feature list. The v7 feature reflects the mounted filesystem. SDK clients query the live report and retain fallback compatibility with older kernels. CONTRACT.ELF live capability checks passed on all three targets. |

## Local verification

- x86-64 `build-x86_64.ps1 -Test -TestIntel`, RV64 `build-riscv64.ps1 -Test`, and AArch64/Pi 5 kernel builds.
- Three-target QEMU cross-architecture matrix for shell, exec, fork, pipeline and persistent data.
- Worker I/O with lock-order assertions enabled, scheduler checks, SMP lifecycle and three-cycle kernel soak.
- AArch64 host ASan/UBSan process-state and file tests, sanitized package checks, ABI freeze check and documentation checks.
- Final AArch64 QEMU process-policy (Cortex-A53/A76), governance (single-core/SMP), unified poll, local sockets, POSIX runtime and package ecosystem checks passed after module extraction.
- Extracted SDK live capability test on AArch64, RV64 and x86-64.
- Local reports and UART captures are under `build/tasks462-471/`; the directory is generated locally.

GitHub Actions qualification and physical hardware acceptance require their own
successful runs. Keep the outstanding architecture features open until their
specified guest or hardware tests pass.
