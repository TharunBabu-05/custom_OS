# 0006 Move from a brokered kernel to concurrent kernel paths in stages

- **Status:** Proposed
- **Date:** 2026-12-23

## Context

[ADR 0002](0002-smp-ownership.md) keeps privileged state on the boot CPU.
Worker CPUs run EL0 slices and handle a small set of local syscalls: scalar
reads, environment, arguments, working directory, memory info, credentials and
some pipe and file transfers. Everything else is brokered back to the boot
CPU, and the kernel runs with IRQs masked and polls devices. That made SMP safe
to bring up, but one slow syscall stalls every process. Examples are software
P-256 work, a FAT32 check of a large disk, and a polled USB transfer.

Two constraints limit the options:

- BCM2712 aborts exclusive load/store instructions on Normal-NC memory, so a
  lock word must live in a cacheable mapping (`smp_lock_bind_atomic()`).
- No Raspberry Pi 5 is available for verification (see
  [the hardware freeze](../hardware-freeze.json)). QEMU's multi-threaded TCG
  runs CPUs truly in parallel, which catches many races but not Pi memory
  ordering or cache effects.

## Decision

Grow concurrency one subsystem at a time. Each stage needs a QEMU stress test
before it is enabled by default, and a Pi capture before it is called "works".

1. **Measure.** Report per-syscall broker time and the longest IRQ-masked
   interval; the scheduler already prints `broker_svc` and `dispatch_samples`.
   Exit: a regression check that fails if the longest masked interval grows.
2. **Split long operations.** Run long kernel jobs as preemptible kernel
   tasks with IRQs enabled between bounded steps: software signature
   checks, filesystem scrubs and repairs, package verification. The calling
   process waits; others keep running. Exit: a QEMU test runs a P-256
   verification while another process meets a 10 ms timer deadline.
3. **Per-subsystem locks.** Replace "boot CPU owns it" with an `smp_lock` on
   a cacheable word for one subsystem at a time, in this order: page
   allocator (already locked), VFS read paths, TCP/UDP socket tables,
   descriptor tables. Each subsystem then joins the worker-local syscall set.
   Exit per subsystem: SVCFUZZ on four CPUs plus a subsystem stress test,
   and lock-order checks under `-DebugMemory`.
4. **Interrupt-driven I/O.** Move completion handling for VirtIO block and net
   to IRQ-driven paths on QEMU first. The RP1, xHCI and SDHCI drivers follow
   only after the hardware freeze is lifted.

## Progress

- **Stage 1 (2026-12-23): done.** Every EL0 exception handled by the kernel,
  direct or brokered, is timed in `kernel/process/kernel_latency.c`. The
  monitor command `kernellatency [reset]` prints the count, mean, maximum, a
  histogram from under 10 µs to 1 s or more, and the five slowest sources
  (syscall number, `irq` or `fault`).
  [`scripts/test-kernel-latency-qemu.py`](../../scripts/test-kernel-latency-qemu.py)
  runs a fixed workload and fails against
  [`docs/kernel-latency-budget.json`](../kernel-latency-budget.json).
  On QEMU cortex-a76 ×4: about 13,950 exceptions, mean 5–6 µs, worst
  3.2–3.3 ms, no exception at 10 ms or more. The worst source is the `fault`
  path, where demand-loaded program pages are read from USB storage with IRQs
  masked, which makes it the first target for stage 2. A deliberate 30 ms
  stall in one syscall made the check fail and named that syscall.

## Alternatives considered

- **Rewrite as a fully preemptible SMP kernel in one step:** rejected. It
  cannot be verified without hardware and would invalidate every capture.
- **Big kernel lock:** rejected in ADR 0002; it keeps the stalls.

## Consequences

- The broker stays the safe default until a subsystem passes its stage.
- Worker-local syscall additions remain the unit of progress, as in the
  existing "local scalar syscalls" work.
