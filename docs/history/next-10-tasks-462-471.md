# Tasks 462–471 — Kernel modularization, SMP scaling and architecture parity

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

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
| 467 | Partial. RV64 and x86-64 now implement `UOS_CLONE_NEWPID`, nested PID allocation and direct-child visibility. x86-64 cancels and reaps surviving namespace members before publishing the namespace root's exit. FORKCHK exercises nested IDs and teardown. Mount/root namespace resolution, uid/gid/file-mask isolation, namespaced IPC/local sockets, and VM grant/revoke remain open. Full NSCHK and POSIXCHK acceptance remains open. |
| 468 | Implemented and QEMU-verified. x86-64 uses shared run-queue selection and EDF accounting, tick-aligned deadline reservations, admission control, budget throttling, periodic release, weighted scheduling and inherited CPU sets. XLIB and X86SMP verify PIE/library entropy, scheduler validation and preemption across Multiboot and UEFI. |
| 469 | QEMU-verified. OVMF PC and Q35 verify GOP geometry, shared framebuffer renderer, live console output and scroll readback. PS/2 and the shared xHCI USB HID path each drive the shell, including a USB-only fixture with i8042 disabled. Physical PC acceptance remains pending. |
| 470 | Implemented for the qualified RV64 guest profile. Four guest vCPUs run concurrently via SBI host workers. Versioned SHA-256 checkpoints persist guest RAM, VS registers, timers, console queues, virtual device state and an attached read-only disk image. A four-hart QEMU fixture saves active guest harts, restores after reboot, verifies VirtIO block read/write rejection and console TX/RX, rejects corrupted checkpoints, and checks filesystem integrity. The block image is bounded to 64 KiB, MMIO access currently supports 32-bit load/store instructions, and the interrupt status is polled. |
| 471 | Implemented. `SYSTEM_STATS` with `UOS_STATS_ABI_CAPS` reports the running kernel architecture, ABI major/minor and feature list. The v7 feature reflects the mounted filesystem. SDK clients query the live report and retain fallback compatibility with older kernels. CONTRACT.ELF live capability checks passed on all three targets. |

## Local verification

- x86-64 `build-x86_64.ps1 -Test -TestIntel`, RV64 `build-riscv64.ps1 -Test`, and AArch64/Pi 5 kernel builds.
- Three-target QEMU cross-architecture matrix for shell, exec, fork, pipeline and persistent data.
- Worker I/O with lock-order assertions enabled, scheduler checks, SMP lifecycle and three-cycle kernel soak.
- AArch64 host ASan/UBSan process-state and file tests, sanitized package checks, ABI freeze check and documentation checks.
- Final AArch64 QEMU process-policy (Cortex-A53/A76), governance (single-core/SMP), unified poll, local sockets, POSIX runtime and package ecosystem checks passed after module extraction.
- Extracted SDK live capability test on AArch64, RV64 and x86-64.
- Local reports and UART captures are under `build/tasks462-471/`; the directory is generated locally.

## Follow-up verification

- Full `build-riscv64.ps1 -Test` exercises the normal two-hart and single-hart guests as well as the four-hart checkpoint, VirtIO and corruption-rejection fixture. The checkpoint UART logs are `build/riscv64-virt/rv64-checkpoint-{save,restore,reject}.log`.
- `build-x86_64.ps1 -Test -TestIntel` checks the shared scheduler and PID namespace regressions and boots separate UEFI PS/2 and USB keyboard fixtures.
- The shared USB host tests and AArch64 two-tier USB hub hotplug suite pass after the keyboard-controller changes. The final AArch64 handoff and Pi 5 kernel builds also pass.
- The three-architecture shell, exec, fork, pipeline and persistence matrix passed again. Its existing fork check now requires the RV64 and x86-64 PID namespace markers. The local report is `build/tasks462-471/follow-up-matrix.md`.
- The checkpoint restore fixture additionally verifies malformed VirtIO descriptor-chain rejection and device queue restoration, including unchanged attached disk bytes after the source file is replaced.
- Syscall ABI v1.1, documentation synchronization and all 199 classified evidence captures pass.

GitHub Actions qualification and physical hardware acceptance require their own
successful runs. Keep the outstanding architecture features open until their
specified guest or hardware tests pass.
