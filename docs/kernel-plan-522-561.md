# OurOS kernel plan · tasks 522–561

These 40 tasks turn the OurOS kernel from a brokered, mostly polled design
into a preemptible SMP kernel with a real memory hierarchy, a complete process
model and a disk-backed system. They carry out
[ADR 0006](adr/0006-kernel-concurrency.md) (concurrency in stages) and
[ADR 0007](adr/0007-portable-kernel.md) (one process core for all three
architectures). Every task can be built and verified on the host or in QEMU
now. Raspberry Pi 5 captures are listed [at the end](#pi-5-captures-when-hardware-returns)
and become acceptance once hardware is available again.

## Starting point

- **Execution model.** Each CPU has one EL1 stack. A syscall cannot sleep in
  the middle of the kernel: it either finishes, or the process records a wait
  and the boot CPU makes it runnable again later. The boot CPU owns all run
  queue changes and brokers most syscalls with IRQs masked, and most drivers
  poll. `UOS_SYS_WRITE` to the console busy-waits on the PL011 transmit FIFO.
- **Address space.** The kernel and the current process share TTBR0; TTBR1 is
  unused and the kernel is identity mapped. Programs load at 1 GiB, general
  mappings use a 1 GiB arena at 2 GiB, and the kernel heap has its own 1 GiB
  arena.
- **Physical memory.** A buddy allocator (orders 0–10, RAM below 32 GiB) with
  per-CPU magazines and zone reports. Shared and copy-on-write pages are
  counted, but there is no general page reclaim.
- **File data.** An 8-page (32 KiB) block cache plus a small write cache.
  There is no page cache shared by `read` and mappings, and lazy ELF pages
  are copied from an in-kernel copy of each segment. Swap (`page_swap.c`) is a
  prototype with 64 compressed 1 KiB RAM slots and 8 disk slots.
- **Files.** `/` is RAMFS (64 nodes, 4 KiB per file); persistent files live
  only under `/data` on OurFS v7.
- **Limits.** By default 8 foreground processes and 3 services (raised with
  `proclimits`), 3 threads per process, 4 EL1 kernel tasks, a 16-entry I/O
  ring and 1 KiB pipes.
- **Scheduling.** Per-CPU FIFOs with stealing, priorities and partitioned EDF.
  The boot CPU keeps a 100 Hz tick; workers use one-shot timers.
- **Portability.** x86-64 and RV64 run their own process and syscall code;
  they share only the policy module (ADR 0007 stage 1) and the libraries.

## Rules for every task

1. **Verifiable now.** Each task adds a host or QEMU test that fails before it
   and passes after it, and wires that test into CI.
2. **Pi 5 safety.** A change to the Pi 5 boot path (MMU layout, exception
   entry, console, interrupt setup) keeps the previous path selectable at
   build time until a Pi capture exists. README maturity stays below
   **works** until then (ADR 0006).
3. **Frozen drivers stay frozen.** Paths in
   [`hardware-freeze.json`](hardware-freeze.json) are not changed.
   Interrupt-driven RP1, xHCI and SDHCI wait until the freeze is lifted.
4. **ABI.** v1.1 numbers and meanings never change. New calls are appended to
   the end of the table and reported through `UOS_STATS_ABI_CAPS`; the first
   one raises `OUROS_SYSCALL_ABI_MINOR` to 2 ([ADR 0001](adr/0001-syscall-abi.md)).
5. **Latency only improves.** [`kernel-latency-budget.json`](kernel-latency-budget.json)
   may be lowered but never raised to hide a regression.
6. **One core.** New kernel features land in the shared core. x86-64 and RV64
   receive them through tasks 557–558, not through their own kernels (ADR 0007).
7. **Reviewable commits.** Split each task into commits that pass
   `scripts/check-commit-scope.py`.

## Batch 7 · Kernel execution model

| ID | Task | Acceptance |
| --- | --- | --- |
| 522 | Define the architecture interface the shared core needs (ADR 0007 stage 2). | One header lists everything the core may ask of an architecture: the saved user frame (arguments, return value, PC, SP), user copy in and out, kernel stack and context switch, address-space switch, TLB invalidation, FP state save, timer and IPI. AArch64 implements it with today's code, and the full QEMU suite passes with no behaviour change. A host build of the core links against a stub architecture, so nothing in the core can depend on AArch64 directly. |
| 523 | Give every thread its own kernel stack. | Each EL0 thread owns a 16 KiB EL1 stack with an unmapped guard page, allocated from the kernel heap arena, and exception entry switches to it. Each CPU also keeps an emergency stack, so a kernel stack overflow prints a crash report naming the thread instead of faulting recursively. A QEMU fixture that recurses inside a test syscall hits the guard and is reported. After 1,000 thread create and exit cycles, page and heap counts return to the baseline. |
| 524 | Let syscalls sleep inside the kernel. | Kernel wait queues with timeouts, wakeups from IRQs, other CPUs and signals, and a kernel context switch between threads. Sleep, pipe read and write, futex wait and event wait are converted first, and none of them goes back through the boot-CPU broker to finish. SVCFUZZ passes on four CPUs. With 32 threads blocked in pipe reads, a compute process still gets its full CPU share. The DPOR model (`tests/concurrency_model_host.c`) finds no lost wakeup. |
| 525 | Stop busy-waiting for the console (ADR 0006 stage 2). | `UOS_SYS_WRITE` to the console copies into a bounded transmit ring and returns, or sleeps while the ring is full; nothing polls the PL011 with IRQs masked. On QEMU the ring drains from the transmit interrupt. On the Pi 5 it drains from the timer tick, with the polled path still selectable, until a capture shows the PL011 transmit interrupt working. Panic and early-boot output keep a synchronous path. A QEMU test writes 64 KiB to the console while another process meets a 10 ms timer deadline. |
| 526 | Make the kernel preemptible and split long operations (ADR 0006 stage 2). | A per-CPU preemption count. IRQs stay enabled in kernel code outside spinlocks and IRQ handlers, and the scheduler can switch threads at preemption points. Software P-256 signing and verification, OurFS v7 scrub and repair, and package verification run as preemptible kernel work while the caller sleeps. The latency test runs each one beside a 10 ms deadline task without a miss, and the warm `max_us` budget drops from 5 ms to the measured value (target 1 ms). |

Do 522 first: it decides the shape of 523 and 524. Start the in-kernel test
runner from task 561 alongside 522, because every later batch uses it.

## Batch 8 · Concurrent kernel subsystems (ADR 0006 stages 3 and 4)

| ID | Task | Acceptance |
| --- | --- | --- |
| 527 | Check lock order and lock context automatically. | Extend the debug lock-order checks in `include/io_lock_order.h` to every `smp_lock` and sleeping lock. Each lock gets a class, the first order seen between two classes is recorded, and a reversed order, a sleep while holding a spinlock, or a non-IRQ-safe lock taken in an IRQ handler prints both call sites. Lock words stay in cacheable memory (the BCM2712 rule in [ADR 0002](adr/0002-smp-ownership.md)). The full QEMU suite under `-DebugMemory` reports nothing; a seeded inversion and a seeded sleep inside a spinlock are both reported. |
| 528 | Run VFS read paths on any CPU. | Reference-counted open files, a lock per mount and read-mostly lookups let `open`, `read`, `stat` and `readdir` on `/boot` and OurFS v7 `/data` run on the calling CPU. SVCFUZZ on four CPUs and a parallel `find` and `hash` stress over 10,000 files pass with clean lock checks, and `kernellatency` shows these calls are no longer brokered. |
| 529 | Make descriptor tables safe for concurrent threads. | Descriptor lookup uses the existing RCU (`include/rcu.h`); `dup`, `close` and close-on-exec take a per-process lock. When one thread closes a descriptor that another is reading, the read either finishes or fails cleanly, and the object is freed exactly once. A DPOR model and a QEMU stress of 8 threads racing `close`, `dup`, `read` and `write` pass with no leaks. |
| 530 | Give the network stack its own locks and interrupt-driven VirtIO-net. | Per-socket locks and a lock per protocol table let send, receive, accept and close run on any CPU. VirtIO-net completions arrive by interrupt on QEMU; the frozen RP1 Ethernet driver keeps polling. Four TCP streams on four CPUs run at the same time, the total throughput is recorded against the current build, and the TCP, UDP, DNS and TLS suites pass. |
| 531 | Take the process lifecycle off the boot CPU. | `fork`, `exec`, `exit`, `wait` and signal delivery run on the calling CPU under a process-table lock and per-process locks, and cross-CPU signals use an IPI. The broker keeps an explicit table of the calls it still owns, `kernellatency` reports the brokered share, and CI fails if a reference workload's brokered share rises. A bounded fork-and-exit storm on four CPUs returns pages, handles and ASIDs to the baseline. |

Do 527 first so the other four tasks are checked as they land. The order of
528–531 follows ADR 0006: file reads, descriptors, sockets, then processes.

## Batch 9 · Physical memory and reclaim

| ID | Task | Acceptance |
| --- | --- | --- |
| 532 | Track every physical page. | A page frame table holds a reference count, flags, owner and list links for each managed page, using at most 64 bytes per 4 KiB page (1.6 % of RAM). Shared, copy-on-write, page-table, heap and DMA pages all use it. `pageaudit` cross-checks every frame against its owner, and host tests cover reference overflow, double free and use after free under `-DebugMemory`. |
| 533 | Add a page cache shared by `read`, `write` and mappings. | File data lives in cached pages indexed by file and offset and shared by `read`, `write`, file mappings and the OurFS v7 writer; the 8-page block cache stays for metadata. Dirty pages are written back by a kernel thread and by `fsync`, keeping v7's journal ordering. Large-file hash and compare tests pass, the seeded v7 power-cut fixtures still recover, and a 64 MiB sequential read in QEMU is at least twice as fast as today (measure the baseline first). |
| 534 | Reclaim memory under pressure. | Active and inactive lists for file and anonymous pages, min, low and high watermarks per zone, a background reclaim thread, and bounded direct reclaim when an allocation would fail. In a 512 MiB QEMU guest, reading files that total 2 GiB completes, free memory stays above the min watermark, and the latency budget holds while reclaim runs. |
| 535 | Replace the swap prototype with general swap. | Anonymous pages are written to a swap partition or file, page-table entries record where each one went, and a fault reads it back. Pages stay encrypted with a per-boot key as `page_swap.c` does today, and the 64-slot RAM and 8-slot disk limits go away. A 256 MiB QEMU guest runs a 768 MiB anonymous working set to completion with every page hash-verified; swap contents are discarded at boot. |
| 536 | Choose out-of-memory victims predictably and warn early. | When reclaim fails, the OOM policy picks the process using the most memory relative to its budget, skips services marked critical, and stops it with a structured report (process, reason, memory use). Processes can wait for memory-pressure events on a descriptor. Every `oomchk` scenario picks the expected victim, and the shell stays responsive. |

532 comes first. 533 and 534 need it, 535 needs 534, and 536 needs both 534
and 535.

## Batch 10 · Virtual memory

| ID | Task | Acceptance |
| --- | --- | --- |
| 537 | Move the kernel into the upper half of the address space. | The kernel image, a linear map of all RAM, the heap arena and per-CPU data move to TTBR1, and TTBR0 holds only the current process. A new `vmaudit` command shows that no kernel address appears in user tables, an EL0 probe of every former kernel range faults, and the full QEMU suite passes on the Cortex-A53 and Cortex-A76 profiles. The Pi 5 build keeps the identity-mapped layout selectable until a capture exists. |
| 538 | Randomize the kernel's virtual base (KASLR). | At boot the kernel picks its base and linear-map offset from the DTB `rng-seed` or the hardware RNG and relocates itself. Two QEMU boots report different bases; crash reports, `ucrash`, `flightview` and the GDB stub still resolve symbols; the release profile shows no kernel addresses to EL0. |
| 539 | Replace fixed mapping slots with a tree of mapped regions. | Each address space keeps its mappings in a balanced tree, so the 1 GiB arena and the 4-region legacy limit no longer bound general mappings; after 537 a process can use the whole TTBR0 range. `mmapchk` creates and removes 10,000 mappings with randomized placement, and fault lookup time stays flat as the count grows. |
| 540 | Map files through the page cache and share program text. | `MAP_SHARED` writes reach the file through writeback, `MAP_PRIVATE` copies on write from cached pages, and `msync`, partial `munmap` and `mprotect` work. The ELF loader maps text and read-only data from the page cache instead of copying from the in-kernel segment copy. Two processes see each other's shared writes, data survives `msync` and a reboot, and eight instances of one program share their text pages. |
| 541 | Use large pages and wider ASIDs. | The linear map and large anonymous regions use 2 MiB blocks where alignment allows, and 16-bit ASIDs are used where `ID_AA64MMFR0_EL1` reports them. For the same workload, page-table pages and full TLB invalidations drop, and `asidbench` shows no full flush with more than 255 live processes on QEMU. |

537 comes before 538 and 541, and 539 before 540. 540 also needs the page
cache from 533.

## Batch 11 · Scheduling, time and CPUs

| ID | Task | Acceptance |
| --- | --- | --- |
| 542 | Add a fair scheduling class. | Ordinary processes move from today's priorities and weights to a fair class that tracks weighted virtual runtime; EDF and fixed-priority real-time classes run above it. With mixed weights on four CPUs, each process's CPU share over 10 s is within 5 % of its weight, and EDF deadlines are still met. |
| 543 | Add high-resolution timers and a tickless kernel. | Per-CPU timer queues with microsecond resolution back sleeps, timeouts and user timers. A CPU with no runnable work, or a single runnable thread, stops its periodic tick. On an idle four-CPU QEMU guest, timer interrupts fall below 10 per second per CPU, and a timer test reports wakeup latency percentiles. |
| 544 | Balance load and place wakeups well. | Run queues are balanced from their load averages, a waking thread goes to an idle CPU near its last one, and live FP/SIMD state migrates between CPUs. Eight CPU-bound and eight interactive processes on four CPUs keep every CPU above 90 % busy, and the interactive p99 wakeup latency stays under 2 ms in QEMU. The FP migration check left open in the earlier roadmap passes. |
| 545 | Take CPUs offline and back online. | `cpu offline N` moves the CPU's threads, timers and IRQ routes elsewhere and turns it off with PSCI `CPU_OFF`; `cpu online N` brings it back. 100 offline and online cycles under load leave no stranded thread, timer or page. |
| 546 | Measure real-time latency and bound priority inversion in the kernel. | A cyclictest-style tool measures timer wakeup latency under CPU, memory, file and network load, and CI budgets its p99 and maximum. Kernel sleeping locks pass their waiter's priority to the holder: in a seeded test, a high-priority thread blocked on a lock held by a low-priority thread is not delayed by medium-priority work. |

This batch can start once Batch 7 is done. Full tickless operation in 543
also needs the interrupt-driven I/O from 530 and 554, because interactive and
network sessions tick today only to poll devices.

## Batch 12 · Processes, threads, signals and IPC

| ID | Task | Acceptance |
| --- | --- | --- |
| 547 | Make threads a general resource. | The 3-threads-per-process limit gives way to the process budget. Thread-local storage, detach and join, per-thread signal masks and a thread-safe libc (per-thread `errno`, locked stdio, a thread-safe allocator). 64 threads per process on four CPUs pass mutex, condition variable and futex stress, and the libc tests pass with threads. |
| 548 | Complete the signal model. | Handlers with masks and flags, an alternate signal stack, restart of interrupted syscalls (built on 524), `SIGCHLD`, `SIGALRM`, stop and continue for job control, and a fault address for `SIGSEGV` handlers. A signal conformance suite passes on AArch64, and on x86-64 and RV64 after tasks 557–558. |
| 549 | Enforce credentials everywhere. | Real, effective and saved UID and GID, supplementary groups and irreversible privilege drops. The VFS checks owner, group and mode on every open, create, rename, unlink and exec on OurFS v7 and the RAM filesystems, and privileged kernel operations require an explicit capability rather than monitor access. A permission matrix test (owner, group and other, each with read, write and execute) passes, and a dropped privilege cannot be regained. |
| 550 | Add one readiness API for every descriptor type. | An epoll-style interface reports readiness for files, pipes, sockets, timers, signals and process exit, with level and edge triggering; the existing multi-source waits become a wrapper over it. A test server keeps 256 TCP connections and 64 timers in one event loop, and the DPOR model finds no lost wakeup. |
| 551 | Account for and limit resources. | Per-thread user and system CPU time; limits on open files, address space, CPU time, process count and stack; process groups and sessions with a controlling terminal. `ps` and `top` show them. Hierarchical groups extend today's page budgets with CPU and process-count limits. Each limit returns its documented error when reached, and measured CPU time matches a calibrated busy loop within 2 %. |

548 and 550 need sleeping syscalls from 524. Do 547 before 548, because
per-thread signal masks come with the thread work.

## Batch 13 · Storage and the VFS

| ID | Task | Acceptance |
| --- | --- | --- |
| 552 | Give the VFS name and inode caches and a real mount table. | Reference-counted inodes and a name cache with negative entries speed up path lookup; any filesystem can be mounted on any directory; symbolic links are followed with a depth limit where the filesystem supports them. Warm path lookups are at least three times faster in a benchmark, unmount refuses a busy mount, and a concurrent rename and unlink stress passes. |
| 553 | Boot with a disk-backed root and start user space from init. | OurFS v7 is mounted as `/` and a page-cache-backed tmpfs at `/tmp`, without the RAMFS 64-node and 4 KiB limits. A user-space init (PID 1) starts services from a configuration file, reaps orphans and shuts down cleanly. QEMU boots to a shell with `/` on v7, files persist across reboots, and a failed root check falls back to today's RAM root with a clear message. |
| 554 | Add an asynchronous block layer. | Request queues with merging and a deadline scheduler, asynchronous submission with completion callbacks, interrupt-driven VirtIO block completions on QEMU (ADR 0006 stage 4), and explicit flush and FUA requests for filesystems. Sequential and random throughput on VirtIO block and QEMU NVMe is recorded against the current build, and the v7 `fsync` and power-cut fixtures pass. Pi storage drivers keep their current path while frozen. |
| 555 | Support large files end to end and check data online. | 64-bit sizes and offsets through the VFS and every file syscall, without the v5-era `VFS_FILE_MAX` limit on OurFS v7; delayed allocation with extent preallocation; and online v7 scrub as preemptible kernel work. A 4 GiB file is written, read back and hash-checked in QEMU, and a scrub runs during a workload within the latency budget. |
| 556 | Test crash consistency systematically. | Record every block write during a workload, then replay each prefix, plus the reorderings the flush rules allow, onto a copy, run `fsck-v7` and check file contents. Several thousand crash points across create, rename, append, truncate, `fsync` and mapped-file writeback leave no unrecoverable image, and the harness runs in CI. |

553 needs 552 and the page cache from 533. 554 needs 524, and 556 should run
against every later storage change.

## Batch 14 · Portability, hardening and kernel quality

| ID | Task | Acceptance |
| --- | --- | --- |
| 557 | Port RV64 to the shared core (ADR 0007 stage 3). | RV64 builds on the shared process, syscall and VFS core behind a build switch, `scripts/test-cross-arch.py` passes on both implementations, and the old RV64 runtime is deleted. |
| 558 | Port x86-64 to the shared core (ADR 0007 stage 4). | The same acceptance on x86-64. The remaining policy difference, refusing to restrict a process that has live threads, disappears. |
| 559 | Harden kernel memory. | Every kernel mapping is writable or executable, never both. Page tables, exception vectors, the syscall table and other boot-time data become read-only after initialization, guard pages surround kernel stacks, and PAC and BTI are enabled when the CPU reports them (QEMU `-cpu max`). A hardening self-test that writes kernel text, read-only data and read-only-after-init data, and executes heap memory, gets a contained fault and a report each time. |
| 560 | Trace and inspect the kernel. | Static tracepoints for scheduling, syscalls, page faults, IRQs, locks and reclaim write to per-CPU ring buffers, exported to Perfetto through the existing `flightview` path. `/proc` gains per-process status, memory maps, open descriptors and a new `vmstat` report. With tracing off the cost is within measurement noise; with scheduler tracing on it stays below 3 %. |
| 561 | Test the kernel from the inside and measure coverage. | An in-kernel unit test runner, also built on the host, for the allocators, VM, scheduler and VFS. Syscall conformance and fuzzing on RV64 and x86-64 (left open by task 513). QEMU code coverage of the kernel with a floor enforced in CI, and a 12-hour SMP soak run. |

Port RV64 and x86-64 after Batch 8, so they move onto the concurrent core
instead of the broker it replaces. Tasks 559–561 can run alongside any batch.

## Suggested order

1. Batch 7 (522–526), with the first version of the test runner from 561.
2. Batch 8 (527–531).
3. Batch 9 (532–536) and Batch 11 (542–546) side by side.
4. Batch 10 (537–541).
5. Batch 12 (547–551) and Batch 13 (552–556).
6. Tasks 557–558, then the rest of 559–561.

## Progress

- **522 (2026-12-24): done.** [`include/arch.h`](../include/arch.h) is the
  interface; AArch64 implements it and
  [`scripts/check-arch-interface.py`](../scripts/check-arch-interface.py)
  builds and links the core against a stub architecture. Details are in
  [ADR 0007](adr/0007-portable-kernel.md#progress).
- **523 (2026-12-24): done on QEMU; Pi 5 capture pending.** Every EL0 thread
  takes its exceptions on its own 64 KiB kernel stack in the top 64 MiB of
  the kernel heap arena, with an unmapped 64 KiB guard below it (the plan's
  16 KiB needs the 3-4 KiB stack frames of the spawn and exec paths shrunk
  first); see
  [debugging](debugging.md#per-thread-kernel-stacks). The virt and
  handoff-test builds enable it; the Pi 5 and Zero 2 W images keep the
  per-CPU stack (`build.ps1 -ThreadKernelStacks on` selects it) until a
  capture exists.
- **524 (2026-12-24): partly done.** A system call can wait inside the kernel:
  `proc_kernel_wait()` parks the handler on the thread's kernel stack
  (`arch_kernel_park`), the boot CPU's kernel loop runs other work and later
  continues the handler (`arch_kernel_resume`), and `proc_reschedule()` never
  switches to a parked thread directly. `UOS_SYS_SLEEP_MS` and
  `UOS_SYS_SLEEP_US` used it first. **Second part (same day):** every system
  call that arms a wait now finishes through `proc_wait_or_schedule()`, so
  pipe and stdio reads and writes, futex (`WORD_WAIT`), event, poll, signal,
  thread join, waitpid, IPC, UDP and file hash waits also wait inside the
  kernel on the boot CPU. Multicore slices, services and brokered calls keep
  the old wait path. Still open: wakeups that do not need the boot CPU, and
  the DPOR and fairness checks.
- **525 (2026-12-24): done on QEMU; Pi 5 capture pending.** The PL011 driver
  queues console output in a 4 KiB transmit ring when the FIFO is full and
  drains it from the boot CPU's timer tick and the PL011 interrupt; worker
  CPUs, early boot and everything after `irq_fatal_stop()` write
  synchronously after flushing the ring, so panics stay complete and in
  order. Only a full ring still waits. `uarttx throttle N` makes QEMU's
  never-full FIFO behave like a slow line for testing. The Pi images keep
  the polled path (`build.ps1 -ConsoleTxRing on` selects the ring) until a
  capture shows it on the Pi 5.
- **526 (2026-12-24): partly done.** Long kernel work can run as a preemptible
  compute job while the caller waits inside the kernel (`proc_compute()` in
  `kernel/process/compute.c`, on the EL1 compute task that file hashes
  already use). Keyring P-256 signing and public-key derivation use it, and
  the warm latency budget dropped from 5 ms to 2 ms. Still open: the per-CPU
  preemption count with IRQs enabled in kernel code, and exec signature,
  package verification and OurFS v7 scrub and repair as compute jobs.
- **527 (2026-12-24): done on QEMU.** In -DebugMemory kernels every
  `smp_lock` has a class (its named class, or one of its own allocated on
  first use), the first order between two classes is recorded with its call
  site, and a reversed order, a sleep while a lock is held (including a
  kernel wait) and a lock taken inside an IRQ handler each print a
  `LOCKDEP:` line with both call sites. A non-cacheable lock word is refused
  (ADR 0002). `scripts/test-lockdep-qemu.py` runs a mixed workload with no
  report, then checks three seeded faults. The workload found a real
  use-after-free in the task 524 latency accounting, now fixed.
- **528 (2026-12-24): first part done.** In multicore rounds, worker CPUs
  answer `read`, `pread` and numbered reads of `/boot` and OurFS v7 `/data`
  files from pages the boot CPU published before the round: the boot file
  page cache and a checked 16 KiB v7 window per open file. A brokered read
  fills the next 16 KiB, so a sequential reader is brokered about once per
  16 KiB instead of once per uncached 512-byte sector. `kernellatency` now
  lists every call that a slice handed to the boot CPU (`slice calls` and
  `brokered svcN`), and `fileinfo` breaks worker read misses down by cause.
  `scripts/test-vfs-local-qemu.py` runs `wc` and `cmp` over both file
  systems on four CPUs: 266 of 270 reads ran on the calling CPU (before: 81
  of 138). Still open: path `open`, `stat` and `readdir` on worker CPUs
  (they need a lookup cache and a lock per mount), SVCFUZZ and a 10,000-file
  `find` and `hash` stress under the lock checker.
- **529 (2026-12-24): done for file descriptors on QEMU.** Threads of one
  process on several CPUs close and dup2 plain file descriptors on the
  calling CPU under a per-process descriptor lock; every slice copies table
  entries under the same lock. The last close of a file only detaches it,
  and the file is released at the next round boundary, which serves as the
  grace period (no slice runs across one). The table rules live in
  `kernel/process/fd_table.h`. `tests/concurrency_model_host.c` replays them
  under all 1,260 interleavings of two readers, two closes and a dup: every
  read finishes with a live file or fails with EBADF, and every file is
  released exactly once; releasing at close time instead would use a freed
  file in 658 of them. `scripts/test-fd-race-qemu.py` runs two
  `THRCHK.ELF fdrace` processes of four threads each on four CPUs: about
  2,300 local closes, 4,000 local dup2s and 800 deferred releases, no open
  file left, and no lock or KASAN-lite report on the -DebugMemory kernel.
  Per-process tables keep the existing four-thread limit, so the eight
  threads come from two processes. Still open: sockets, pipes and other
  descriptor kinds, close-on-exec, and descriptor lookup through
  `include/rcu.h` once worker CPUs keep running across round boundaries.
- **530 (2026-12-24): first part done on QEMU.** VirtIO-net receive
  completions arrive by interrupt: the queue no longer suppresses device
  interrupts, the handler (a new acknowledge-only IRQ binding that never
  queues deferred work) acknowledges the device and kicks the network
  worker, and the scheduler serves a kicked worker at once instead of at
  the next 10 ms tick. Socket writes kick it too, so queued data leaves
  immediately; that alone halved the polled round trip. The frozen RP1
  Ethernet driver keeps polling, and `qnet irq off` keeps the old path.
  `scripts/test-virtio-net-irq-qemu.py` measures both modes. Median 32-byte
  TCP echo: 0.91 ms by IRQ, 19.7 ms polled. One 256 KiB echo stream: 450
  against 257 KiB/s. Four streams on four CPUs at once: 589 against
  435 KiB/s in total (TCP now allows four listeners, one per connection
  slot). TCP, UDP, DNS, TLS and network service suites pass, except the known
  SSH.ELF package size failure. Still open: accept and close on any CPU and
  a lock per protocol table; packet processing still runs on the boot CPU
  between rounds, with the existing hashed per-socket locks for worker
  reads and writes.
- **531 (2026-12-24): first part done.** The broker keeps an explicit table
  of the calls it owns (`proc_broker_owns()`: 115 call numbers, 28 shared
  ones may run on the calling CPU), and a shared-table check counts every
  owned call that still ran locally. `kernellatency` reports the table and
  the brokered share. `scripts/test-broker-share-qemu.py` runs four
  `FORKCHK.ELF storm` processes (100 forks each) at once on four CPUs, plus
  boot-file reads and `THRCHK.ELF fdrace`. It checks that memory, heap
  objects, kernel stacks, ASIDs and open files return to the baseline,
  that there are no table violations, and that the brokered share stays at
  or below [`docs/kernel-broker-budget.json`](kernel-broker-budget.json)
  (470 per mille; three runs measured 456–459). Dropping READ from the
  shared list makes the test fail with 135 violations. Still open: `fork`,
  `exec`, `exit`, `wait` and signal delivery on the calling CPU under a
  process-table lock, and cross-CPU signals by IPI. Each call moved will
  lower the budget.
- **532 (2026-12-24): done on QEMU; Pi 5 capture pending.** Each managed page
  has a 16-byte frame record (0.4 % of RAM): buddy links, a reference count,
  a kind and an owner. It replaces the sparse shared-page reference blocks;
  shared, copy-on-write, page-table, heap, DMA and guest pages all use it.
  `pageaudit` checks every frame against the bitmap and the per-CPU
  magazines, and every live process's page tables and mapped pages against
  their frames. `-DebugMemory` kernels run that owner check after every
  fork. ktest cases on the host and in the kernel cover tagging, use after
  free, double free and reference overflow at 65,535, and
  `scripts/test-broker-share-qemu.py --debug-kernel` audits 18,500 pages
  over 500 forks with no mismatch. On an 8 GiB Pi 5 the table grows from
  16 to 32 MiB; that boot is not verified.
- **533 (2026-12-25): first part done on QEMU.** Clean OurFS v7 file data
  is cached in whole pages (`filesystem/page_cache.c`, page kind `cache`),
  keyed by inode and page and stamped with the v7 revision, so any v7
  mutation retires every cached page. A miss reads up to 64 KiB with one
  v7 call. Kernel reads and the worker read window both fill from it. The
  cache holds up to a quarter of RAM and stops growing while less than an
  eighth is free; `fileinfo` prints `Page cache ...`.
  `scripts/test-page-cache-qemu.py` reads a 64 MiB v7 file twice in
  512-byte calls. Before the change the warm pass took 13.9 s (4,728
  KiB/s); now it takes 5.7 s (11,421 KiB/s), 2.4x. With the cache disabled
  it still takes 13.6 s. The cold pass also improved, from 14.4 to 13.5 s,
  because a miss now reads in one call (and kfile copies with `memcpy`).
  The v7 crash, power-cut workload, durability and offline suites pass.
  Still open: `write` and file mappings through the cache, dirty pages
  with writeback by a kernel thread and `fsync`, and reclaim under
  pressure (task 534).
- **534 (2026-12-25): done for file pages on QEMU.** The general zone has
  min, low and high watermarks. Subsystems with reclaimable pages register a
  shrinker; the page cache is the first. An allocation below the min
  watermark, or one that fails, reclaims in bounded batches (direct
  reclaim). A timer tick below the low watermark returns to the kernel
  loop, which reclaims to the high watermark (background reclaim). The page
  cache's clock is the active and inactive split: a referenced page gets
  one second chance, and each search gives at most 256 of them.
  `scripts/test-reclaim-qemu.py` boots a 128 MiB guest and reads two
  64 MiB v7 files 32 times (2 GiB) through a cache that evicts about
  239,000 pages. Mapping 48 MiB of anonymous memory then takes about 14,500
  pages back. Free memory never fell below the min watermark, and the
  longest kernel stretch was 930–1,412 µs (budget 2,000). A ktest case
  checks direct reclaim deterministically on the host. Found: the cache's
  entries had exhausted the small kernel heap that user faults need, so
  they now live in PMM pages; and one 48 MiB `munmap` blocks about 30 ms.
  Still open: anonymous pages (needs swap, task 535) and that `munmap`.
- **535 (2026-12-25): done on QEMU.** `page_swap.c` no longer has fixed
  slot arrays. The compressed RAM tier is sized from RAM (at least the old
  64 slots, taken at `swapon`), and up to eight
  `/data` swap files (`swapon PATH MIB`, at most 128 MiB each, the v7 file
  limit) form one swap space, with slot records in PMM pages. Every disk
  page is sealed with AES-128-GCM under a per-boot key, a fresh nonce and
  its slot number, using the crypto extensions; the tag stays in RAM, so
  every read checks the page. Reclaim evicts up to 16 cold pages into
  consecutive slots with one write, swap files are neither synced nor
  read through the page cache, and user page allocations leave the min
  watermark to the kernel so a swap write never runs out of memory.
  `scripts/test-swap-qemu.py` runs a 768 MiB working set in a 256 MiB
  guest with every page verified. A 512 MiB run took 543 s; its swap-ins
  are single 4 KiB reads (swap read-ahead is open). A file left by an
  earlier boot holds only ciphertext under a key that no longer exists;
  `swapon` refuses an existing file rather than deleting it.
- **536 (2026-12-25): implemented; verification pending in CI.** Victims are
  scored in per mille of their allowance (page limit, or all managed pages),
  services take part unless started with `svc start -c`, each stop prints a
  structured `OOM: stopped` report that `oominfo` repeats, and
  `UOS_NFD_PRESSURE_OPEN` (appended to the ABI) gives a pollable pressure
  descriptor. `scripts/test-oom-policy-qemu.py` and `OOMCHK.ELF pressurefd`
  check them.
- **541 (2026-12-25): ASID part implemented; verification pending in CI.**
  With `build.ps1 -Asid16 auto` (on for QEMU targets, off for the Pi images
  until a capture), TCR_EL1.AS selects 16-bit ASIDs where ID_AA64MMFR0
  reports them; the allocator then hands out up to 4,095 ASIDs instead of
  255, `asidinfo` reports `bits=16`, and `scripts/test-asid-qemu.py` keeps 300
  address spaces live (`FORKCHK.ELF wide`) with no eviction. That test first
  passed on 2026-12-25, after three fixes: fork no longer stops at 4 children,
  the children wait on the empty pipe instead of exiting, and
  `proc_task_at()` finds a task by a direct table instead of a list walk
  (300 live children take 1.3 s; 260 took 105 s before). Still open:
  2 MiB blocks for the linear map and automatic large anonymous regions
  (explicit `MAP_HUGETLB` blocks exist; automatic ones would not be
  swappable), and the page-table and TLB-invalidation comparison.
- **541, block part (2026-12-25): implemented; verification pending in CI.**
  The boot linear map already used 1 GiB and 2 MiB blocks. With `thp on`
  (off by default, because blocks cannot be swapped yet), a private
  anonymous read-write mapping of 2 MiB or more is placed 2 MiB-aligned. The
  first fault in each slot it covers whole maps one 2 MiB block, if free
  memory is above the high watermark; otherwise it maps a single page and
  counts a fallback. A `munmap` or `mprotect` that covers part of a block
  splits it into 512 pages first, keeping the data. Fork copies blocks.
  `scripts/test-thp-qemu.py`: a 64 MiB fill used 32 blocks and split each one,
  and ran in 80 ms against 900 ms with 4 KiB pages. Still open: splitting
  blocks under reclaim, so the policy can default to on.
- **539 (2026-12-25): region tree done; wider range open.** Each address
  space indexes its mapped areas in an AVL tree by start address beside the
  sorted list, so fault and access lookups take O(log n). The user VM host
  test creates 10,000 randomly placed mappings, unmaps and splits 4,000
  pages and checks every lookup against a page model; a lookup took 20 ns at
  100 areas and 84 ns at 10,000. Still open: lifting the 1 GiB mmap arena
  (one middle table today) and the 4-region legacy limit, which needs the
  TTBR0-only user layout of task 537.
- **540 (2026-12-25): shared text widened; page-cache mappings open.**
  The system-wide table of shared read-only and executable ELF pages grows
  from 32 to 256 entries, so larger programs no longer fall back to
  private copies, and `scripts/test-elf-share-qemu.py` runs eight
  instances of one program and checks that `elfshare` reports pages saved
  and no private fallback. Shared and private file mappings with
  writeback, `msync`, partial `munmap` and `mprotect` already existed (user
  VM host tests). Still open: mapping and loading file pages straight from
  the page cache (it holds clean v7 pages only; task 533's writeback is
  missing).
- **537 (2026-12-25): audit implemented; upper-half move open.** `vmaudit`
  walks every live TTBR0 tree, foreground and service tasks alike, honouring
  the table and leaf permission bits. It counts EL0-reachable pages, EL1-only
  pages still reachable through TTBR0, EL0 pages outside the user range and
  EL0 pages that are writable and executable. Any page in the last two
  classes prints FAIL. `-DebugMemory` kernels also audit after every fork.
  `scripts/test-vmaudit-qemu.py` checks a service and, on the debug kernel,
  a 100-child fork storm. Still open: moving the kernel image, linear map,
  heap and per-CPU data to TTBR1. The kernel uses physical addresses as
  pointers throughout, so `kernel_pages_in_ttbr0` is not yet zero.
- **538 (2026-12-25): heap and kernel stacks randomized; image move open.**
  With `OUROS_KASLR` (virt and handoff-test; `build.ps1 -Kaslr on` for Pi
  images) the boot CPU puts the 1 GiB heap arena, and the kernel stacks at
  its top, in a random free L1 slot from 384 to 509. The entropy is the
  stack-guard seed (DTB `rng-seed`), or RNDR when the CPU has FEAT_RNG. Boot
  prints `KASLR: heap base=... entropy=...`, and warns as the stack guards
  do when only the timer seeds it. `scripts/test-kaslr-qemu.py` boots until
  two bases differ and runs a fork storm at the new base. The kernel image
  does not move until 537's TTBR1 layout exists, so symbols resolve
  unchanged. Seven bits of slot entropy is a floor, not the goal.
- **542 (2026-12-25): implemented; verification pending in CI.** Ordinary
  processes are in a fair class. Each one's virtual runtime grows by its CPU
  time times NORMAL / weight (weights LOW 1, NORMAL 2, HIGH 4), charged per
  tick on one CPU and per slice in multicore rounds. Dispatch takes the
  lowest virtual runtime, round robin among equals. A task that slept or is
  new starts at most two NORMAL quanta behind the fair clock. A new
  fixed-priority real-time class (`UOS_SCHED_REALTIME`, priority 1–99,
  appended to the ABI) runs before the fair class; EDF still runs before
  both, and priority inheritance keeps its order. `SCHEDCHK.ELF fair`
  measured shares of 142/286/570 per mille against 142/285/571 over 10 s on
  one CPU. `SCHEDCHK.ELF realtime` left a fair spinner 0 ticks during a 1.2 s
  real-time burn (`scripts/test-fair-sched-qemu.py`). Still open: the
  four-CPU share measurement, which depends on the load balancing in 544.
- **543 (2026-12-25): tickless idle implemented; verification pending in
  CI.** Sleeps, timeouts and user timers already used one-shot deadlines
  in counter ticks (`uos_sleep_us`). With `OUROS_TICKLESS` (QEMU builds) the
  monitor waits in WFI instead of spinning. When UART receive interrupts
  are on and nothing needs polling, `irq_idle_wait` stops the 100 Hz tick
  until the next deadline, an interrupt or one second. Ticks missed in an
  early wake count as suppressed. `scripts/test-tickless-qemu.py` measured
  0.9 timer interrupts/s on the idle boot CPU, and `PERF.ELF timer 1000`
  reported 1 ms sleep wakeup latency p50 1,070 us, p99 2,470 us, max
  5,262 us. Still open: stopping the tick with a single runnable thread,
  and idling shells and network sessions (they still poll devices from the
  tick).
- **544 (2026-12-25): placement and FP migration implemented; verification
  pending in CI.** Run queues were already balanced by sampled load
  (`run_queue_sample`, pressure, stealing). A waking task whose CPU already
  has queued work now goes to the nearest allowed CPU with an empty queue
  (`wake_idle` in the multicore summary). Pinned and deadline tasks stay put.
  The open FP migration check now runs: with three or more CPUs online,
  FPCHK switches its own affinity between two other CPUs before each of its
  48 yields while V0-V31 and FPCR hold its pattern. It must end on another
  CPU with the pattern intact. `scripts/test-balance-qemu.py`: eight FPCHK
  processes on four CPUs all passed and all migrated. Still open: the
  90 %-busy and 2 ms interactive p99 measurement with eight CPU-bound and
  eight interactive processes.
- **545 (2026-12-25): implemented on QEMU; verification pending in CI; Pi 5
  capture pending.** `cpu offline 0xAFF` moves the CPU's UART receive route
  home, drops its SGI route and powers it off with PSCI `CPU_OFF`. It
  refuses a CPU with pending batch work or a bound peripheral IRQ. `cpu
  online 0xAFF` brings it back with `CPU_ON` and restores its SGI route.
  `cpu cycle 0xAFF N` repeats both with an IPI round to the other CPUs each
  time, and checks the free page count. Multicore EL0 sessions take their
  CPU set from the CPUs online when they start, so threads never queue on
  an offline CPU. `scripts/test-cpu-hotplug-qemu.py`: 100 cycles, 200 peer
  IPI replies, no page stranded; six FPCHK processes passed on the two
  remaining workers. Still open: offlining a CPU in the middle of a
  multicore EL0 session.
- **546 (2026-12-25): implemented; verification pending in CI.** `PERF.ELF
  timer COUNT load` is a cyclictest-style run. It starts a CPU spinner and a
  memory churner, then measures how late 1 ms sleeps wake.
  `scripts/test-cyclic-qemu.py` checks p99 and maximum against
  [`timer-latency-budget.json`](timer-latency-budget.json): measured p99 2.96
  ms and max 12.1 ms on TCG; budgets 10 and 40 ms, which may only go down.
  PI mutexes now pass real-time priority to the owner transitively, and
  handoff prefers the highest real-time waiter. In the seeded `SCHEDCHK.ELF
  pi` test, an RT 20 waiter blocked behind a fair holder waited 21.8 ms (the
  holder's 20 ms of work) while an RT 10 thread spun for 300 ms. Still open:
  file and network load in the latency run, and inheritance through
  in-kernel locks other than PI mutexes.
- **547 (2026-12-25): implemented; verification pending in CI.** A process
  may have 64 threads (was 3), limited also by the foreground slots and the
  page budget each thread charges. Thread pointers (TLS), join and detach,
  per-thread signal masks, per-thread POSIX `errno` and PI-locked stdio and
  heap already existed. `THRCHK.ELF threads 64` in the multicore shell on
  four CPUs ran 64 threads through a futex barrier, mutex, atomic and
  condition-word stress: 12,800 exact mutex increments and handoffs with
  4,796 futex waits (`scripts/test-threads-qemu.py`). Still open: the libc
  test suite run under threads.
- **548 (2026-12-25): implemented on AArch64; verification pending in CI.**
  Handlers with masks and `SA_ONSTACK`/`SA_NODEFER`, the alternate stack,
  sigprocmask/sigsuspend, SIGALRM and SIGTSTP/SIGCONT job control already
  existed. New: a SIGSEGV handler gets the fault address as its second
  argument and its return retries the instruction. `SA_RESTART` re-executes
  an interrupted wait, using x0 saved at system call entry; as in POSIX,
  sleeps and poll never restart. SIGCHLD reaches a parent with a handler
  when a child stops. `POSIXCHK.ELF signals` checks all of these plus stop
  and continue of a child (`scripts/test-signals-qemu.py`). Still open:
  x86-64 and RV64 after 557–558, and a `siginfo_t` (`SA_SIGINFO`) view.
- **549 (2026-12-25): implemented; verification pending in CI.** Processes
  carry real, effective and saved UIDs and GIDs and up to eight
  supplementary groups (`UOS_CREDENTIAL_SETRES`/`GETRES`/`SETGROUPS`/
  `GETGROUPS`; POSIX `setresuid`, `setuid`, `seteuid`, `setgroups` and the
  getters). Without EUID 0 an ID may only take a current real, effective or
  saved value, so a full drop is final. The RAM filesystem and data extents
  check supplementary groups. Spawn now needs the execute bit, as exec did.
  Capabilities were already an explicit mask that can only narrow.
  `POSIXCHK.ELF creds` (`scripts/test-credentials-qemu.py`) passes 27
  owner/group/other × read/write/execute checks, the supplementary group,
  a temporary drop undone through the saved UID, and a final drop that
  setresuid, setuid and setgroups cannot undo. Still open: auditing every
  VFS rename and unlink path, worker-CPU file calls that see only the
  primary group, and OurFS v7 ownership checks beyond the data extent
  layer.
- **550 (2026-12-25): event sets implemented; verification pending in CI.**
  `UOS_SYS_EVENT_WAIT` with `UOS_EVENT_SET` manages up to four persistent
  sets per process of up to 256 entries each, over every existing event
  source: descriptors (files, pipes, sockets), timers, signals, child exit,
  channels, mailboxes, listeners, UDP and TCP. Each entry is level, edge or
  one-shot and carries a cookie, and a wait returns the ready entries.
  `POSIXCHK.ELF events` (`scripts/test-event-set-qemu.py`) runs eight
  timers, a pipe edge, a one-shot child exit, a signal, then level pipe and
  file entries in one loop. Still open: the 256-connection and 64-timer
  server (TCP has 4 slots and a process 8 timers), rebuilding the older
  multi-source waits on top of sets, and the DPOR model of set wakeups.
- **551 (2026-12-25): limits and CPU times implemented; verification pending
  in CI.** Per-process limits on open files (ENOSPC), address space
  (ENOMEM), live children (EAGAIN), stack (fault) and CPU time (stopped
  with code 152), inherited by children. Only root may raise a limit.
  Kernel time spent on a process's exceptions is now counted as system
  time. Available through `UOS_CGROUP_RLIMIT_*`/`UOS_CGROUP_TIMES` and POSIX
  `getrlimit`/`setrlimit`. Groups already had page budgets and CPU quotas.
  `POSIXCHK.ELF limits` (`scripts/test-limits-qemu.py`) checks every limit,
  that a dropped root cannot raise one, and that a one-second busy loop
  measures 1,000,000 us of CPU for 1,000,001 us of wall time. Still open:
  process groups and sessions with a controlling terminal, a process-count
  limit on groups, and showing the limits in `ps` and `top`.
- **552 (2026-12-25): name cache for FAT32 implemented; verification pending
  in CI.** The VFS caches FAT32 lookups (positive and negative, with the
  directory entry), keyed by volume and path. An entry stays valid while
  the volume's namespace generation is unchanged; every directory-entry
  write and every mount raises it. All VFS FAT32 lookups go through the
  cache, and a FAT32 file's size now comes from its cached entry instead of
  a directory listing. `vfscache [on|off]` reports hits and misses.
  `scripts/test-name-cache-qemu.py`: 2,000 stats of a `/boot` file ran
  20.9× faster above the system call floor, a missing file 21.7×. Still
  open: caching RAMFS, data-extent and v7 lookups, reference-counted
  inodes, mounting any filesystem on any directory, symlinks with a depth
  limit, unmount refusing a busy mount, and the rename/unlink stress.
- **553 (2026-12-25): user-space init implemented; verification pending in
  CI.** `ouros.root=data-overlay` already mounted OurFS v7 over the RAM
  root, and fell back to RAMFS with a message when the data volume was
  missing. New: `INIT.ELF` reads `respawn`, `once` and `shutdown` entries
  (from `/boot/INIT.CFG`, or a path argument) and watches child exits
  through one event set. It restarts respawn jobs at most three times,
  reaps one-shot jobs, and at shutdown sends SIGTERM to every running
  child, reaps them and exits 0. `ouros.startup=init` boots into it.
  `scripts/test-init-qemu.py` checks all of these. Still open: v7 as the
  only root without the RAMFS layer, a page-cache tmpfs at `/tmp`, init as
  PID 1 adopting orphans (the kernel stops children with their parent
  today), and persistence across reboots in this test.
- **554 (2026-12-25): request queue implemented; verification pending in
  CI.** `drivers/storage/block_queue.c` takes asynchronous submissions with
  completion callbacks. It orders requests by elevator with deadline
  dispatch (reads 50 ms, writes 500 ms by default), merges contiguous reads
  into device batches (up to the device's batch limit), treats FLUSH as a
  barrier, and flushes after FUA writes. `tests/block_queue_host.c` checks
  each rule. `blkqbench` on QEMU USB storage
  (`scripts/test-block-queue-qemu.py`) recorded 256 sequential reads in
  6.2 ms queued against 17.1 ms direct, and random reads in 28.3 against
  31.3 ms. Still open: moving the filesystems onto the queue,
  interrupt-driven VirtIO block and NVMe completions, and the v7 `fsync`
  and power-cut fixtures through the queue.
- **555 (2026-12-25): first part.** The kfile descriptor layer now keeps
  64-bit offsets and lengths (`struct kfile_status`; the user ABI's
  `uos_file_info` was already 64-bit), so the descriptor layer no longer
  limits files to 4 GiB; each filesystem keeps its own limit. The online
  v7 scrub already ran step by step from the maintenance scheduler
  (`ourfs_v7_scrub_step`). Still open: v7 files beyond the
  128 MiB large-index limit (needs a wider logical block index in the
  format), delayed allocation with extent preallocation, the 4 GiB
  write-and-hash test in QEMU, and measuring a scrub against the latency
  budget during a workload.
- **557, 558 (2026-12-25): first part.** `include/arch_riscv64.h` and
  `include/arch_x86_64.h` implement the inline half of `include/arch.h` with
  each ISA's real registers. RV64: a0–a7 with the number in a7, `sepc`,
  `sstatus.SPP`, `scause`/`stval` decoding. x86-64: rdi, rsi, rdx, r10, r8,
  r9 with the number in rax, iret frame, CR2 and page-fault error bits.
  `scripts/check-arch-interface.py` now compiles all 48 shared-core sources
  for RV64 and x86-64 behind `OUROS_ARCH_RISCV64` and `OUROS_ARCH_X86_64`,
  links them with the out-of-line stub and fails on any AArch64 symbol.
  `include/exception.h` and `include/cpu.h` no longer assume AArch64 there.
  Still open: the RV64 and x86-64 layers implementing the 51 out-of-line
  operations and entry code that saves these frames, booting the shared
  core on both, `scripts/test-cross-arch.py` on both implementations, and
  deleting the old RV64 and x86-64 runtimes.
- **559 (2026-12-25): W^X audit and fault self-test implemented;
  verification pending in CI.** Kernel mapping kinds were already W^X by
  construction, and kernel stacks already had guard pages (task 523).
  `hardentest` walks the kernel tables, including the heap arena. On QEMU
  `-cpu max` it found 405,342 writable, 303 executable, 349 read-only and 0
  writable-and-executable pages. Stores to kernel text and to read-only
  data, and an instruction fetch from a heap page, each faulted and were
  contained by the MMU probe handler. It also reports PAC and BTI support
  (`scripts/test-hardening-qemu.py`). Still open: read-only-after-init for
  page tables, vectors and the syscall table (the RAM map uses 2 MiB blocks
  that would need splitting), and building and enabling PAC and BTI.
- **560 (2026-12-25): implemented; verification pending in CI.** The flight
  recorder (per-CPU rings, exported as Perfetto JSON by `trace dump` and
  shown by `flightview`) already traced syscalls, IRQs, switches and page
  faults. It now also traces reclaim (direct and background, with pages
  freed) and contended lock acquisitions. `/proc` already had per-process
  `status` and `maps`. It gains `/proc/PID/fd` (open descriptors and their
  kinds), `/proc/vmstat` (free pages, page cache, swap, watermarks,
  reclaim, OOM and transparent block counters), and lookups of supervised
  service tasks. `scripts/test-trace-proc-qemu.py` reads both files and
  runs PERF with tracing off and on. Still open: a trustworthy overhead
  figure (QEMU run-to-run noise was larger than the tracing cost: the
  traced run was 39 % faster) and the 3 % scheduler-tracing budget.
- **556 (2026-12-24): done for the filesystem library.**
  `tests/ourfs_v7_crash_host.c` records every sector write and flush of a
  39-operation workload (create, append, rename, truncate, overwrite, move,
  unlink in three directories), then rebuilds the disk a power cut would
  leave at every point: all flushed writes plus all unflushed ones, and
  eight random subsets of the unflushed ones. Each of the 4,745 images is
  recovered (open, journal replay, resume), must pass `ourfs_v7_validate()`
  and must hold the state after one whole operation, never older than the
  last one whose writes were flushed. It runs with the v7 host tests in CI;
  skipping the replay or losing a flushed epoch makes it fail. Mapped-file
  writeback joins it with the page cache (task 533).
- **561, coverage and soak (2026-12-25): implemented; verification pending
  in CI.** `scripts/coverage-floor.py` builds the ktest, run-queue, user VM,
  block-queue and heap host suites with gcov and enforces per-file line
  floors in [`coverage-floor.json`](coverage-floor.json). Floors only rise.
  Today: 79.4 % of 2,808 lines, with `run_queue.c`, `edf.c`,
  `deadline_queue.c` and `block_queue.c` at 100 %, `heap.c` 88 %,
  `user_vm.c` 83 %, `pages.c` 68 % and `ramfs.c` 64 %. CI runs it.
  `scripts/soak-smp-qemu.py` repeats a four-CPU workload (FPCHK
  migration, CPU offline/online cycles, a fork storm, page owner audit and
  vmaudit) and fails on any FAIL or on lost free pages. CI runs 10 minutes;
  the 12-hour run is `--minutes 720`. The soak found two bugs, both fixed:
  the tickless monitor ignored input after a multicore session, and an
  offline could lose a CPU in deep idle. After the fixes, 114 iterations in
  10 minutes passed with no page lost. Still open: QEMU-level coverage of
  the kernel image, syscall conformance and fuzzing on RV64 and x86-64
  (they need 557–558), and a recorded 12-hour run.
- **561, first part (2026-12-24).** The in-kernel test runner:
  `ktest [SUITE]` runs suites from `kernel/ktest` (allocators, scheduler
  queues, RAMFS) in the kernel and natively on the host; see
  [debugging](debugging.md#in-kernel-unit-tests). Coverage, cross-architecture
  conformance and the soak run are still open.

## Pi 5 captures when hardware returns

These tasks change behaviour that QEMU cannot confirm on the Pi 5. Each one
stays below **works** until its capture exists.

- **523, 524, 526:** exception entry on per-thread stacks and kernel
  preemption on the Cortex-A76, under the same four-CPU workloads.
- **525:** the real cost of console output at 115200 baud, then the PL011
  transmit interrupt before it becomes the Pi default.
- **527–531:** lock words in cacheable memory on BCM2712 under four-CPU
  stress, because exclusive accesses to Normal-NC memory abort.
- **533, 554:** page cache and block layer over USB storage, including cache
  maintenance around DMA.
- **537, 538, 541:** the upper-half kernel, KASLR and block mappings with
  the Pi firmware's memory map and DTB placement.
- **543, 545:** tickless timers and PSCI `CPU_OFF` and `CPU_ON` with the Pi
  firmware.
- **553:** booting with `/` on OurFS v7 from spare media, with a power cut.

## Not in this plan

New device drivers, the desktop, network protocols and packaging are out of
scope. The frozen Pi-only drivers stay as they are, and new hardware support
starts only after the freeze is lifted.
