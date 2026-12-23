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
only on x86-64. Behaviour also differs. For example, x86-64 and RV64 do not
implement `UOS_SYS_POLICY_GET` or `UOS_SYS_POLICY_RESTRICT`. Both return
`UOS_ERROR`, so nothing is bypassed, but per-process sandbox permissions only
exist on AArch64.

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

## Alternatives considered

- **Keep three kernels:** rejected; every security fix needs three reviews.
- **Drop x86-64 and RV64:** possible if the ports cost more than they return,
  but the cross-architecture SDK depends on them.

## Consequences

- Until stage 3, release notes must state that sandbox permissions are
  AArch64-only.
- The ABI stays frozen at v1.1 throughout; only kernel internals move.
