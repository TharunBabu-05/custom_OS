# 0002 Keep cross-CPU work and device ownership explicit

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

OurOS supports up to 4 cores on Raspberry Pi 5 and QEMU SMP profiles on AArch64, RISC-V 64 and x86-64. BCM2712 Normal-NC memory aborts exclusive load/store instructions (`LDAXR`/`STXR`), and device state (VirtIO rings, RP1 MMIO, RNG200, mailbox, scheduler queues) cannot safely be mutated concurrently without clear CPU ownership and lock ordering.

## Decision

Worker CPUs execute scheduled EL0 slices and bounded queue jobs while the boot-CPU broker (`kernel/process/sched_broker.c`) retains privileged or device-coupled syscalls. Worker-local read-only queries (such as `UOS_SYS_CREDENTIALS`) validate user pointers against the slice snapshot without bypassing worker boundaries.

Use `struct smp_lock` (`include/smp_lock.h`) when data may live in Normal-NC memory (falling back to Lamport's bakery algorithm unless explicitly bound to a cacheable word with `smp_lock_bind_atomic()`). Protect global hardware state such as RNG200 (`drivers/random/pi5_rng200.c`) under SMP locks and atomic counters.

On x86-64 (`arch/x86_64/process.c`), treat scheduling (`x86_sched_lock`), page-table (`x86_vm_lock`) and filesystem (`x86_fs_lock`) state as distinct lock domains: validate and copy under `x86_vm_lock`, then release it before issuing remote TLB shootdowns. On RISC-V 64 (`arch/riscv64/hypervisor.c`), coordinate cross-hart VM halt state (`vm->halted`, `vm->stop_workers`) with release/acquire atomics.

## Alternatives considered

- **Single global kernel lock (BKL):** rejected because it serializes EL0 compute and defeats multi-core EDF scheduling.
- **Unconditional exclusive atomics on all globals:** rejected because BCM2712 aborts exclusives on Normal-NC mappings.

## Consequences

- Debug lock-order checks (`OUROS_DEBUG_MEMORY`, `include/io_lock_order.h`) verify acyclic acquisition across `LOCK_CURSOR`, `LOCK_NAMESPACE`, `LOCK_SOCKET`, `LOCK_HEAP` and `LOCK_PAGES`.
- `fork()` and worker teardown paths must roll back partial allocations cleanly (e.g., returning `UOS_ENOMEM` on `arch/x86_64/process.c` handle copy failure) rather than dropping descriptors silently.
