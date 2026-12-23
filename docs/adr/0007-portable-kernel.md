# 0007 Converge the x86-64 and RV64 kernels on the shared process core

- **Status:** Proposed
- **Date:** 2026-12-23

## Context

AArch64 uses the process, syscall and VFS core in `kernel/process`,
`kernel/syscall` and `filesystem/`. The x86-64 and RV64 targets have their own
process and syscall implementations (`arch/x86_64/process.c`,
`arch/x86_64/syscall.c`, `arch/riscv64/runtime*.c`) and share only libraries:
the page allocator, heap, FAT32, OurFS v7, TCP and crypto. Fixes therefore land
up to three times; commit `1472fb4` fixed fork and futex bugs that existed
only on x86-64. Behaviour also differs. For example, until stage 1 x86-64 and
RV64 did not implement `UOS_SYS_POLICY_GET` or `UOS_SYS_POLICY_RESTRICT`. Both
returned `UOS_ERROR`, so nothing was bypassed, but per-process sandbox
permissions only existed on AArch64.

## Decision

Make the AArch64 core portable behind a small architecture interface, then
move x86-64 and RV64 onto it. Do not add new features to the per-arch kernels
in the meantime.

1. **Shared policy first.** Move pure decisions out of AArch64-only files:
   which permission each syscall needs, syscall filter rules, credential
   checks and argument limits. Call them from all three kernels. Exit:
   host unit tests for the shared module; x86-64 and RV64 implement
   `POLICY_GET` and `POLICY_RESTRICT` with it and pass the same EL0/Ring 3
   policy checks in QEMU.
2. **Architecture interface.** Define what the core needs from an
   architecture: the saved user frame (arguments, return value, PC, SP), user
   copy in and out, address-space switch, TLB invalidation, FP state save, and
   the timer and IPI. AArch64 implements it with the current code.
3. **Port one target.** Build RV64 (simpler MMU and boot) on the shared core
   behind a build switch, run the cross-architecture acceptance suite
   (`scripts/test-cross-arch.py`) on both implementations, then delete the old
   RV64 runtime.
4. **Port x86-64** the same way.

## Progress

- **Stage 1 (2026-12-23): done.** [`kernel/syscall/policy.c`](../../kernel/syscall/policy.c)
  holds the permission table, narrow-only permission checks, filter
  validation and merging, and the filter lookup. AArch64 calls it instead of
  its private copies; a host test checks the shared table against the former
  AArch64 table for every syscall number. x86-64 and RV64 now implement
  `UOS_SYS_POLICY_GET` and `UOS_SYS_POLICY_RESTRICT`, apply filter rules at
  syscall entry and permissions in their file and network paths, revoke
  writable files and sockets when those permissions are dropped, and copy the
  policy to forked, spawned, threaded and pipeline children. The pipeline
  output file counts as a write by the caller. `tests/policy_check.c` gives
  the same result on all three architectures in QEMU. One difference
  remains: x86-64 refuses to restrict a process that has live threads
  (`UOS_EBUSY`) instead of revoking handles on other CPUs.

## Alternatives considered

- **Keep three kernels:** rejected; every security fix needs three reviews.
- **Drop x86-64 and RV64:** possible if the ports cost more than they return,
  but the cross-architecture SDK depends on them.

## Consequences

- Sandbox permissions and syscall filters now apply on all three
  architectures; other process features still differ until stage 3.
- The ABI stays frozen at v1.1 throughout; only kernel internals move.
