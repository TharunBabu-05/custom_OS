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
2. **Stop waiting on devices inside syscalls, then split long operations.**
   First the console: `uart_putc()` busy-waits while the PL011 transmit FIFO
   is full, and `UOS_SYS_WRITE` runs it with IRQs masked (see Progress). Then
   long kernel jobs become preemptible tasks with IRQs enabled between bounded
   steps: software signature checks, filesystem scrubs and repairs, package
   verification. The calling process waits; others keep running. Before each
   change, extend the stage 1 workload so it exercises the path. Exit: a QEMU
   test runs the slow operation while another process meets a 10 ms timer
   deadline, and the warm latency budget is lowered to match.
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
  histogram from under 10 µs to 1 s or more, and the five slowest sources:
  a syscall number, `irq`, `data-abort`, `instruction-abort`, `fp-trap`,
  `fatal-fault` or `other-exception`.
  [`scripts/test-kernel-latency-qemu.py`](../../scripts/test-kernel-latency-qemu.py)
  runs a fixed workload twice in one boot and checks the second (warm) pass
  against [`docs/kernel-latency-budget.json`](../kernel-latency-budget.json).
  A deliberate 30 ms stall in one syscall made the check fail and named that
  syscall.
- **Correction to the first stage 1 note.** It blamed the 3.3 ms worst case on
  demand-loaded program pages read from USB storage. That was wrong. Lazy
  program pages are copied from a kernel-memory copy of the ELF segment
  (`struct legacy_elf`), so a page fault does no storage I/O. Timing each phase
  and repeating the workload in the same boot showed the real cause: QEMU
  translates each kernel code path to host code the first time it runs. On
  the cold pass the worst case is 2.8–6.8 ms (usually an instruction abort);
  on the warm pass it is 290–694 µs over four runs, mean 3–6 µs, none at
  1 ms or more. Code-page faults cost about 130 µs warm, and the I-cache sync
  at most 19 µs.
- **Main hardware blocker (estimated, not measured).** The warm worst case is
  `UOS_SYS_WRITE` to the console. QEMU's PL011 never fills its transmit FIFO,
  so it hides the real cost. On the Pi 5 at 115200 baud, every byte beyond the
  FIFO costs about 87 µs with IRQs masked: about 4 ms for an 80-byte line and
  about 42 ms for a 512-byte write, assuming a 32-byte FIFO. No Pi capture shows
  the PL011 in interrupt mode, so a transmit design that relies on UART
  interrupts cannot be verified until the hardware freeze is lifted.

- **Stage 2 (2026-12-24): partly done** (kernel plan tasks 523-526). Every EL0
  thread has its own kernel stack, so a system call can wait inside the
  kernel on the boot CPU (task 524). Console output that finds the PL011
  FIFO full waits in a transmit ring drained by the timer tick instead of
  busy-waiting with IRQs masked (task 525; QEMU builds, the Pi images keep
  the polled path until a capture). Keyring P-256 signing and public-key
  derivation run as preemptible kernel compute jobs while the caller waits
  (task 526, `kernel/process/compute.c`): in QEMU each operation spans about
  ten 10 ms timer slices, and `scripts/test-kernel-compute-qemu.py` checks
  that `UOS_SYS_KEYCTL` no longer blocks the kernel for 2 ms. The warm
  latency budget dropped from 5 ms to 2 ms. Still open: exec signature and
  package verification and OurFS v7 scrub and repair as compute jobs, and a
  preemptible kernel with IRQs enabled outside spinlocks.

- **Stage 3 (2026-12-24): started** (kernel plan task 528). Worker CPUs read
  `/boot` and OurFS v7 files from caches the boot CPU fills between rounds,
  with read-ahead, so most file reads no longer end the slice.
  `kernellatency` reports, per syscall number, how often a call made in a
  multicore round ran on its own CPU and how often it was brokered.
  Threads on several CPUs also close and dup2 file descriptors under a
  per-process descriptor lock (task 529); the round boundary is the grace
  period after which a closed file is released. VirtIO-net completions
  arrive by interrupt in QEMU and wake the network worker at once (task
  530); the Pi's RP1 Ethernet driver still polls. The broker lists the
  calls it owns, and CI holds a reference workload's brokered share to a
  budget that may only go down (task 531).

## Alternatives considered

- **Rewrite as a fully preemptible SMP kernel in one step:** rejected. It
  cannot be verified without hardware and would invalidate every capture.
- **Big kernel lock:** rejected in ADR 0002; it keeps the stalls.

## Consequences

- The broker stays the safe default until a subsystem passes its stage.
- Worker-local syscall additions remain the unit of progress, as in the
  existing "local scalar syscalls" work.
