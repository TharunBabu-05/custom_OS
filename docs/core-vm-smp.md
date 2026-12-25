# Phase 63 Core OS foundations

## Immutable ELF page sharing

The loader can share read-only and executable pages between live processes
and services launched from `/boot`. Each launch still reads and validates the
ELF. A page is reused only when its virtual address, permissions, initialized
length and bytes all match. Zero-filled tails remain identical. Stacks and
heaps use private pages. ELF images from writable mounts use private backing
throughout.

The boot CPU owns the reference table. Each address space keeps its own
ASID and page tables. Teardown invalidates the departing ASID before dropping
references, and frees the physical page after its final reference. Successful
and failed image replacements use the same reference release path. The table
tracks up to 32 physical pages, and a full table falls back to private backing.
Executable pages use the existing cache clean and publish path when loaded.
[Arm cache maintenance guide](https://developer.arm.com/community/arm-community-blogs/b/architectures-and-processors-blog/posts/caches-self-modifying-code-implementing-clear-cache)

`elfshare` reports resident RX and RO pages, total mappings, current and peak
pages saved, reuse count and capacity fallbacks. With two `ELFCHK.ELF t`
services, two physical pages serve four mappings. Stopping one service leaves
two mappings. Stopping the last service reduces the resident counts to zero.

### Copy-on-write ELF data

Writable ELF pages from `/boot`, including BSS, can share their initial
contents through read-only, non-executable mappings. The boot CPU handles a
first store by copying the page when other mappings still reference it, or
by making it writable in place for its sole remaining owner. Instruction and
write faults on genuine RX or RO pages still follow the normal EL0 fault path.

Kernel output through a syscall resolves the same permissions. A buffer
crossing multiple COW pages prepares all replacements before publishing new
mappings. Allocation or mapping failure frees staged copies and leaves the
old mappings intact. The existing page-table publication path invalidates the
target ASID before EL0 resumes. Workers send these faults to the boot CPU
after their round quiesces.

The `ELF COW templates` line in `elfshare` reports page and reference counts,
pages saved, private copies, in-place promotions, and failed transitions. Two
`ELFCHK.ELF t` services share two writable templates across four references.
The regular `ELFCHK.ELF` check exercises direct stores, cross-page syscall
output, isolation, and reinitialization after `exec`.

### Process fork

`uos_fork()` resumes the caller at the same instruction in parent and child.
The parent receives the child PID and the child receives zero. The child
inherits the calling registers, FP/SIMD state, thread pointer, arguments,
environment, working directory, permissions and scheduling priority.
Foreground ancestry governs wait, cancellation and cleanup. The child
inherits the parent's execution deadline when one exists.

Fork retains physical pages and marks private writable ELF, heap and
committed stack mappings read-only until the first write. The PMM keeps
sparse reference counts and clears private backing on the last release.
Stores and syscall output copy a shared page or promote a sole owner's
mapping. Heap shrink retains the parent's pages and `exec` drops the
child's old mappings. Failed fork releases staged files, pages and tables
before returning an error to the parent.

Regular numbered and token file handles keep their values and flags across
fork. Their offsets and append status are shared, and each process closes
its own handles. The parent retains ownership of sockets, timers, IPC
endpoints and pending events. Fork refuses callers in pipeline stages and
callers that own or map explicit VM regions. The existing process and
file-handle quotas also apply.

Run `run /boot/FORKCHK.ELF` at the EL0 shell. The monitor's `forkinfo`
reports successful and refused forks, live shared pages, copies, promotions
and failed copy-on-write transitions.

## Current scheduler

With routed secondary workers online, normal foreground launches and the
shell use one runnable FIFO per CPU. Ready services participate in those
rounds. A new task joins the shortest eligible queue. A returning task
prefers its last CPU and rejoins the tail. Each CPU takes its own queue's
head first. An idle CPU can then take the oldest task from the longest
remaining queue. Parked workers have no queue in a new session.

The boot CPU owns all queue changes. Dispatch removes the task before
publishing the slice. Workers return to kernel mappings before the boot
CPU handles traps and requeues runnable tasks. Tasks that block join
again on wakeup. Cancellation and teardown remove any queued entry before
the process slot is reused. A round with work on secondary CPUs can run
while the boot CPU coordinates in EL1. Sessions without a routed worker
use the boot-CPU scheduler.

`Run queues` reports the active lane mask, steals, migrations, worker-only
rounds and dispatch totals in boot/worker order. The `RunQueues` QEMU
suite checks balancing after a fault and exits, pipeline and job cleanup,
slot reuse and dispatch around a parked worker.

The kernel runs up to eight CPUs: the boot CPU and seven workers
(`SMP_WORKER_LIMIT`, task 619). A device tree with more secondary CPUs
than that still refuses SMP. The run-queue lanes, the OurHV host slots and
every per-CPU table follow the same limit. The `UOS_TERMINAL_CPU_TIME` ABI
record still holds four CPUs, so an eight-CPU guest reports the first
four there.

### Weekly soak

`scripts/soak-smp-qemu.py --cpus 4|8` repeats FPCHK migration (6
programs on four CPUs, 12 on eight), ten offline and online cycles of one
CPU, a 100-child fork storm, `pageaudit` and `vmaudit`. A soak fails on
any FAIL line, if free pages fall by more than 64 between the first and
last iteration, or if a least-squares trend over all iterations loses more
than 32 free pages per hour. `--report` writes the samples and the trend
as Markdown. `.github/workflows/soak.yml` runs it every Saturday for 12
hours, as three chained four-hour links on four and on eight CPUs. It
boots the kernel and disk of the latest main verification run, publishes
the combined trend report, and opens an issue with the console log when a
link fails.

The kernel reports both assigned `peak` and `measured_peak`, the maximum
number of slices with at least one millisecond of simultaneous execution.
On the Pi, four `SPIN.ELF` processes reached `measured_peak=4`. All ended
with the expected timeout code 124, and shutdown released the GIC routes
and worker stacks. [Four-CPU batch capture](../proofs/pi5-four-cpu-el0-2026-11-28.txt)

### Worker slice timers

`smpirq on` opens each worker's banked GICv2 timer PPI 30 if the line is
disabled, inactive, clear of pending interrupts and level-triggered. The
worker arms its EL1 physical timer for the earlier of its EL0 quantum
end and the scheduler deadline published for that round. It
disables it before completing an expiry interrupt. A syscall or fault
cancels the outstanding deadline before the worker restores the kernel root.
The boot CPU can send the existing SGI if a slice is still running 20 ms
beyond its local deadline. Workers with an unavailable PPI use SGIs at the
same deadline. `smpirq off` releases the routes and restores the saved
banked settings. [Arm Generic Timer](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/Generic%20Timer.pdf?revision=c710e7a7-9f52-4901-8c9d-91b19f44f9c7)

`smptimer` displays each worker's route, arms, expiries, cancellations and
watchdog stops. After a batch, arms equal expiries plus cancellations. The
boot CPU still services EL0 traps, drivers and the existing user timer and
event waits.

Four-core Cortex-A53 and Cortex-A76 QEMU runs recorded local expiries on
every worker, balanced timer counts, zero watchdog stops and restored
routes. Both runs exercised demand paging, an isolated EL0 fault,
pipelines and job control. The Pi recorded 67 local expiries on each
worker, zero watchdog stops, a contained fault and clean route release.
[Worker timer capture](../proofs/pi5-worker-timers-2026-11-28.txt)

### Scheduler wait queues

Foreground applications and supervised services have separate indexed
deadline queues. Each process can publish one timeout for a sleep,
signal wait, raw terminal read, UDP receive, IPC operation or event wait.
Readiness and signals can complete a wait early. Completion, cancellation
and teardown remove the entry immediately. The monitor's `waitinfo` command
reports the outstanding entries in both queues.

The scheduler uses the two queue heads together with user timer objects,
execution budgets and service retries to select the next comparator
deadline. Due waits become runnable on the boot CPU after readiness checks
and after all workers have returned for that round. The same queue
implementation orders user timer objects by their deadlines and tokens.

Noninteractive sessions without an active network worker use the selected
deadline as a one-shot wakeup. Interactive and network sessions wake no
later than the next periodic tick for device polling. Runnable EL0 work
keeps the periodic scheduler tick and can end early at the queued
deadline on both the boot CPU and workers. Idle entry leaves IRQ delivery masked
until after `WFI`, so a pending interrupt can wake the CPU before the
handler consumes it. [Arm interrupt prioritization](https://documentation-service.arm.com/static/5ed6547eca06a95ce53f9321)

`deadlineinfo` shows arms, expiries, cancellations, suppressed periodic
ticks and maximum comparator-to-handler delay in counter ticks. Deliberate
idle suppression is excluded from the periodic timer's skipped count.
The counters reset at `timerstart`. The one-shot IRQ resumes foreground
scheduler work and leaves user copies and device polling outside its handler.
Multicore reports include `deadline_preemptions` for all lanes and
`worker_deadline_preemptions` for secondary CPUs.

Both QEMU CPU profiles woke a 250 ms sleep with one deadline IRQ and 25
suppressed periodic ticks. They also passed user timer events, including
concurrent waiters, and the periodic register-preservation check. The Pi
repeated the 250 ms sleep twice with 25 suppressed ticks each, delivered
the 75 ms event, and released all timer objects after both concurrent
checks. The largest recorded IRQ delivery delay was 369 counter ticks at
54 MHz. [Idle deadline capture](../proofs/pi5-idle-deadlines-2026-11-28.txt)

## Phase 63 multicore EL0 batches

### Local scalar syscalls

The boot CPU and workers complete four scalar syscalls within an EL0
slice. They read monotonic time, the process PID, the argument count, or
the process's own policy mask. The scheduler publishes those scalar inputs
when it dispatches each slice. It uses the boot CPU's counter frequency on
every lane so the clock conversion follows the same ABI. [Arm Generic Timer](https://developer.arm.com/documentation/102379/latest/)

The exception updates only saved `x0` and returns to EL0 with the slice timer
still armed. Cross-process lookups, policy changes and image replacement end
the slice and go through the boot CPU. The worker-local buffer calls below
can finish in place after validating every required page.
The next dispatch takes a fresh snapshot after policy changes or `exec`.

`worker_syscalls` counts calls completed on secondary CPUs. `worker_svc_mask`
records which calls ran there, using bits `0x1` for time, `0x2` for PID,
`0x4` for argument count, and `0x8` for self policy. The per-process syscall
total includes both local calls and brokered calls.

Both four-core QEMU profiles reported mask `0xf` while running the exec,
policy and timer checks together. They also passed timer preemption of four
spin processes, isolated an EL0 fault and released the IRQ routes. The Pi
reported all four worker syscall types and completed both timer checks.
The exec and permissions checks timed out at the two-second batch limit.
Use `appmulti -t 10` for the full mixed acceptance batch.
[Partial Pi capture](../proofs/pi5-scalar-syscalls-partial-2026-11-28.txt)

### Batch execution

`appmulti` runs two to eight ELF paths with a two-second default batch
budget. `appmulti -t SECONDS` accepts 1–30 seconds for heavier tests. It
requires at least two online workers with
verified GICv2 SGI routes. Up to three workers execute distinct EL0
contexts in one round. The architectural counter sets each worker's
quantum. Workers return their integer registers, stack pointer and thread
pointer, then restore the canonical root before the boot CPU processes the
traps. Brokered syscalls, driver operations and EL0 mapping changes remain
serialized on the boot CPU. `appsmpshell` uses the same scheduler for
interactive jobs and pipelines. Supervised services can join foreground
rounds. The monitor runs them on the boot CPU between foreground sessions.

The kernel heap has its own worker-safe lock. It takes the PMM lock only
when acquiring or releasing backing pages. `smpmem` exercises allocation,
growth and release from the boot CPU and each worker and checks both
allocators for leaked ownership. Hard IRQ handlers stay outside the heap.

The batch reports the maximum number of simultaneous assignments and the
number of pairs whose measured slices overlapped for at least one
millisecond. The context-switch count measures dispatches. The preemption
count measures scheduler preemptions from timer or deadline interrupts.
The kernel retains mappings and halts if a worker cannot be confirmed
quiescent.

## Demand-zero pages

`uos_vm_reserve(pages, rights, &token)` reserves up to 32 private pages as
read-only or read/write, with execution disabled. Eager and demand-backed
regions share the existing 48-page address-space budget. A first EL0 data
access to an eligible unmapped page allocates zeroed physical RAM and retries
the instruction. Checked syscall buffers validate the whole range before
allocating the missing pages. A failed page allocation leaves the range
unpublished. `uos_vm_info` exposes `UOS_VM_DEMAND` and `resident_pages` on
reservation rows. Protection changes govern both current and future pages.
Unmap, exec, and process teardown release resident pages.

## Mapping updates and TLB invalidation

The scheduler selects an 8-bit address-space ID (ASID) through `TTBR0_EL1`.
The kernel uses tag 0. The boot CPU owns a pool of 12 user tags for eight
foreground slots, three service slots, and one staged `exec`. Each live
address space has its own tag. An `exec` gets a distinct tag while the old
image remains usable. All scheduled roots share the same global kernel
mappings and mark their EL0 leaves non-global. A normal switch writes the
tagged root without invalidating the TLB. [Arm translation control](https://support.arm.com/documentation/111107/2026-09/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)

The boot CPU clears changed user leaves, completes `ASIDE1IS`, and publishes
the replacements. It also completes a scoped invalidate before recycling a
tag or freeing backing pages. Workers have returned to the kernel root
before either operation. `smptlb map` still uses full `VMALLE1IS` broadcasts
when changing the global test alias. [Arm ASID invalidation](https://support.arm.com/documentation/ddi0601/2024-06/AArch64-Instructions/TLBI-ASIDE1IS--TLB-Invalidate-by-ASID--EL1--Inner-Shareable)

`asidinfo` reports active tags, assignments, reuses, mapping invalidations
and retirements. `asidbench` compares 512 synthetic root switches per case
using the same kernel mappings, with and without a full local invalidation.
Its ticks measure the two switch sequences. Application throughput needs a
separate workload. The Cortex-A53 and Cortex-A76 QEMU acceptance checks use
the same virtual addresses in distinct processes and exercise exec,
permission changes, faults, services and tag reuse.
The Pi verified four overlapping EL0 slices, eight image replacements in
one process, 15 tag retirements and zero tags left allocated. The tagged
microbenchmark took 16,792 ticks versus 38,138 with full invalidation.
[ASID capture](../proofs/pi5-asids-2026-11-28.txt)

## Cache-aware DMA

`rp1dmatest cached` uses one dedicated write-back scratch page for its
descriptor, source, destination and guards. It enables the boot CPU data
cache for the transfer, cleans and invalidates the scratch page before
device ownership, and invalidates it again before inspecting the result.
The test restores the cache setting and DMA claims on normal completion.
The opt-in write-back heap profile adds an exclusively CPU-owned heap
arena and reserves non-cacheable pages for xHCI and GEM DMA. In that
profile the RP1 scratch test preserves D-cache enable on return.
[Cache profile and DMA inventory](cache-profile.md)
The Pi USB controller workspace now obtains a contiguous PMM run inside
the live inbound DMA window. [Arm cache coherency fundamentals](https://developer.arm.com/community/arm-community-blogs/b/soc-design-and-simulation-blog/posts/extended-system-coherency---part-1---cache-coherency-fundamentals)

## Raspberry Pi acceptance

The Cortex-A53 and Cortex-A76 QEMU profiles passed the multicore batches,
interactive seven-stage pipeline and four-job run, demand paging, and the
four-core remap. The native MMU and RP1 fixtures passed. The verified boot
update replaces `OUROS.IMG` and adds `PAGECHK.ELF` on the Phase 61 profile.

Run one command at a time over serial. The first two commands run in the
startup shell and the rest run at the kernel monitor.

```text
run /boot/PAGECHK.ELF
exit
resinfo
smpstart
smpirq on
smptlb map
appmulti /boot/BUSY.ELF /boot/BUSY.ELF /boot/PAGECHK.ELF
appmulti /boot/SPIN.ELF /boot/SPIN.ELF /boot/FAULT.ELF
appsmpshell
source -e /boot/PROCS35.OSH
exit
rp1dmatest cached
rp1dmatest cached
smpirq off
smpstop
fileinfo
resinfo
storagetest
datacheck
```

The Pi passed the demand-zero check from the startup shell and from a
secondary. The three-worker batch reported 26 overlapping pairs. The fault
batch reported 98 overlapping pairs, two 124 timeouts and a contained fault
with code 125. All four CPUs passed every remap stage. The multicore shell
completed the seven-stage pipeline and reaped all 23 children. Both cached
DMA copies passed. The workers released their routes and stacks, open files
returned to zero, and resource claims returned to 8/16. USB reads and the
mounted v4 data bank passed after cleanup. [Pi serial capture](../proofs/pi5-core-smp-vm-dma-2026-11-27.txt)

## Exclusive-monitor PMM lock

The BCM2712 aborts exclusive load/store transactions to Normal-NC memory,
so SMP locks were Lamport bakery locks over plain loads and stores.
[Abort capture](../proofs/pi5-cpu-atomic-abort-2026-11-24.txt) When a
write-back profile is active (the default), `smpstart` binds the shared
physical-page allocator lock to a word allocated from the write-back heap
arena. Every CPU maps that arena Normal-WB inner shareable with its D-cache
on; workers whose cache bits differ are powered off at startup. The lock
then uses an `LDAXR`/`STXR` compare-exchange with the same timeout budget
and owner checks. Under `ouros.cache=nc` it keeps the bakery path, as does
the SMP work-queue lock, whose `smplock` test covers bakery withdrawal.
`smpstart` prints `PMM lock: exclusive monitor on a write-back word.` or
`PMM lock: bakery (uncached profile).` [Lock](../kernel/scheduler/smp_lock.c)

## Page frame table

Every managed physical page has a 16-byte frame record next to its buddy
links (task 532): a reference count, a kind (`free`, `kernel`, `user`,
`table`, `heap`, `dma`) and an owner. Allocation gives a page one
reference and the kind of its pool; user pages, page-table pages, kernel
heap backing and guest memory are retagged where they are allocated
(`page_set_kind()`). A page freed or cached in a per-CPU magazine has no
references. Sharing a page (copy-on-write fork, shared ELF text, guest
memory) adds references up to 65,535; only user pages can be shared, and
the old sparse reference blocks are gone. A free of a free page or of a
shared page is refused and counted (`bad_frees`).

`pageaudit` checks every frame against the bitmap (free frames have no
references, used ones a kind, magazine pages are counted against the
magazines, only user pages are shared) and every live process: its
page-table pages must be table frames with one reference and every mapped
image, stack, heap and `user_vm` page a live user frame. It prints
`Page frames free=.. kernel=.. user=.. table=.. heap=.. dma=.. shared=..
cached=.. bad_frees=..` and `PASS: page owners checked=N mismatched=0`.
`-DebugMemory` kernels run the owner check after every fork and print
`PAGEAUDIT:` on a mismatch (`fork_audits`, `fork_faults`, `fork_pages`).
The `memory.page-frames` and `memory.page-sharing` ktest cases cover
tagging, use after free, double free and reference overflow on the host
and in the kernel; `scripts/test-broker-share-qemu.py --debug-kernel`
audits 500 forks.

## Memory reclaim

The general zone (managed pages outside the DMA, heap and user pools) has
min, low and high watermarks at 1/64, 1/32 and 1/16 of its pages (task
534). A subsystem with reclaimable pages registers a shrinker
(`page_reclaim_register()`); today that is the page cache, whose clock
gives a recently used page one second chance and limits each search to
256 pages so a fault stays within the latency budget. An allocation that
would take the zone below the min watermark, or that fails, first calls
the shrinker in bounded batches (direct reclaim). A timer tick that finds
the zone below the low watermark returns to the kernel loop, whose
`page_reclaim_service()` reclaims back up to the high watermark
(background reclaim). `pageaudit` prints `Page reclaim free=.. min=..
low=.. high=.. lowest_free=.. direct_runs=.. direct_pages=..
background_runs=.. background_pages=.. direct_failures=..` and checks the
zone's free count against the bitmap. Anonymous pages are not reclaimed
yet: that needs general swap (task 535). The `memory.page-reclaim` ktest
case drives direct reclaim with a test shrinker on the host, and
`scripts/test-reclaim-qemu.py` reads 2 GiB through the cache in a 128 MiB
guest and then maps 48 MiB of anonymous memory.

## Worker-local ARG and GETCWD

Besides the four scalar calls, a slice now completes `UOS_SYS_ARG` and
`UOS_SYS_GETCWD` on the CPU that runs it. Their sources, argv and the
working directory, cannot change while the slice runs. Before copying,
the CPU translates every destination page with `AT S1E0W` and checks
`PAR_EL1.F`, so the copy happens only when EL0 itself could write there.
Demand-zero pages, stack growth and bad pointers fail that check and go to
the boot CPU as before. `worker_svc_mask` adds `0x10` for ARG and `0x20` for
GETCWD.

### Worker-local environment and heap reads

`UOS_SYS_ENV_GET` reads the caller's private environment. The worker checks
the input with `AT S1E0R`, checks the output with `AT S1E0W` and uses the
same name and size rules as the boot CPU. `UOS_SYS_MEMORY_INFO` and
`UOS_SYS_MEMORY_PRESSURE` copy immutable heap snapshots taken at dispatch.
Any buffer that needs a fault, copy-on-write or error handling returns to the
boot CPU. Normal memory allocation and environment changes still use the
boot CPU path.

The multicore report's `worker_local_mask` uses bits `0x1` for environment
lookup, `0x2` for heap info and `0x4` for heap pressure.
`worker_local_calls` and `worker_local_brokered` count the completed local
calls and the calls handed back by secondary CPUs. `ENVCHK.ELF local`
exercises these operations, including a cross-page output and bad-pointer
fallback.

### Worker-local boot file reads

During an EL0 round, a worker can also seek an eligible open file, read an
immutable descriptor snapshot, or read and overwrite bytes inside an existing
RAMFS file as UID 0. Aliases share the open file's cursor lock. Worker-local
RAMFS reads and writes take the cursor lock before the namespace lock. Rank
checks reject inversion and recursive acquisition. Growing an existing file,
changing its mapping, and writes with active filesystem watchers go through
the boot CPU between rounds.

The boot CPU validates the FAT32 chain on the first nonempty read and keeps
the resulting sector index with the open file description. During an EL0
round the boot cache is stable. A worker copies from the boot file page cache
(16 pages of 4 KiB) or from resident block-cache sectors without updating
either cache or touching the storage controller. A brokered read of a boot
file also fills the next 16 KiB of that file into the page cache, so a
sequential reader is brokered about once per 16 KiB. The index is released
with the last descriptor that refers to it.

`worker_local_mask` adds `0x8` for `read`, `0x10` for `pread`, `0x20` for
numbered descriptor reads, `0x40` for stdin redirected from a boot file and
`0x80` for `fstat`. Positioned reads leave shared cursors alone. Sequential
reads that share a cursor, cold reads, media-checked devices and buffers
requiring fault handling return to the boot CPU. Worker reads stage the
whole request before publishing bytes to EL0.

The `WorkerBootReads` QEMU suite checks all five paths with both `nc` and
`wb-user`, including a cross-page buffer, an error fallback, descriptor
cleanup and unchanged disk contents.

### Worker-local close and dup2

Threads of one process share its numbered descriptor table. Inside an EL0
round, `UOS_NFD_CLOSE` of a plain file descriptor and `UOS_NFD_DUP2` from one
onto a free slot or another plain file descriptor run on the calling CPU
under the process's descriptor lock (`fd_lock`, lock class `descriptor
table`). Every slice that copies a table entry takes the same lock. A
closed or replaced entry is only detached: when no other slot holds its
file, the file is queued (up to eight per process) and released by
`proc_fd_drain()` at the round boundary, before any brokered call. A thread
that copied the entry before the close therefore finishes its read with a
live file, and one that copies it afterwards gets EBADF. Sockets, pipes,
IPC, timers, watches and calls made while a poll table exists still go to
the boot CPU, and so do RAMFS `remove` and `replace` while a close of the
same process is queued. `worker_local_mask` adds `0x80000`, and the
multicore report adds `fd_local_closes`, `fd_local_dups` and
`fd_deferred_releases`. [`kernel/process/fd_table.h`](../kernel/process/fd_table.h)
holds the table rules; `tests/concurrency_model_host.c` replays them under
all 1,260 orders of two readers, two closes and a dup, and
`scripts/test-fd-race-qemu.py` races eight threads on four CPUs with
`THRCHK.ELF fdrace`.

### Worker reads of checked OurFS v7 data

Small brokered reads can populate one checked 16 KiB window per open file
description. A worker can copy from that window under the cursor lock in
a later EL0 round. A v7 mutation invalidates the windows by advancing the
volume revision. Reads also return to the broker when a shared file
mapping is active. Cold storage I/O, path-based v7 metadata lookup, and
mutation still use the boot CPU. Open v7 readers keep the existing path
lease during rename and unlink attempts.

### Blocking I/O ring submissions

A blocking enter keeps a kernel copy of the pending submissions. A
numbered descriptor's generation must match when a request resumes. Close
and reuse complete the old request with `EBADF`. Timeout or interruption
completes the registered requests with an error and returns the same error
from enter. To retry, consume the completion and enqueue a new submission.
Data buffers are checked when the operation runs.

### Worker-local pipe transfers

Each pipeline ring has its own bounded SMP lock. During a scheduling round
the producer and consumer can move data on their assigned CPUs, including
through numbered aliases. Both lanes validate the entire user buffer before
transferring data. Writes still commit a whole request and reads still drain
the buffered bytes before EOF.

The boot CPU retries transfers after the round when the ring is empty or
full, lock acquisition times out, or the operation needs fault handling.
It owns wait and wake transitions, endpoint closure, cancellation and
cleanup. The per-slice byte counts are folded into the existing pipeline
totals after the workers return.

`worker_local_mask` gains bits `0x100` for stdin, `0x200` for stdout,
`0x400` for numbered reads and `0x800` for numbered writes through pipes.
`worker_pipe_read` and `worker_pipe_written` count bytes transferred by
secondary CPUs. The `WorkerPipes` QEMU suite covers both cache profiles,
checking a seven-stage binary pipeline, numbered aliases, failure paths and
reuse after cancellation.

Worker-local syscall copies validate the user mapping and use unprivileged
AArch64 loads and stores, with PAN active. Eligible numbered RAMFS writes
can overwrite existing bytes on a worker using the file cursor lock.
Workers can also transfer Unix stream data under a lock shared by aliases
of the receiving endpoint. Numbered I/O reports `EAGAIN` locally when a
queue is empty or full. For eligible blocking stdio and shell pipelines, a
worker publishes the blocked operation and leaves its slice. At the round
boundary the scheduler registers the wait, checks readiness and resumes
the SVC on the selected lane. The boot CPU owns connection setup, descriptor
passing and wait registration. This path requires a stable endpoint table
and excludes PTYs and rounds with active edge-triggered poll observation.
Numbered readiness waits record each descriptor generation when they park.
Close or `dup2` invalidates an outstanding wait for the previous endpoint,
even if the same slot holds a readable object by the time the waiter resumes.
The multicore summary reports this path in `worker_local_mask` at bit `0x10000`.
Monitor SHA-256 work checks for EL1 preemption between bounded chunks.
Blocking file mutations, descriptor waits, fork and exec still use the boot
CPU. RCU protects the published mount and process views. General path lookup
through a mutable filesystem continues to depend on its existing synchronization.

### Worker RAMFS mutation and VirtIO completions

Privileged jobs can create directories, create files up to 512 bytes, and
unlink leaves under `/tmp` on a worker. The bounded path uses direct RAMFS
lookup and a shared namespace lock. The boot CPU still handles operations
that need general VFS resolution, watchers, or a different backend. Read-only
RAMFS descriptions pin the inode through unlink and recreation of its name.

QEMU VirtIO block completion validation and network receive-ring harvesting
can use routed workers. The boot CPU owns submission, protocol processing,
and buffer reuse. It joins each completion batch before advancing those
operations. `smpio` reports batches per CPU and peak dispatch duration.
The `Worker I/O scheduler` line reports brokered SVCs, worker pipe and stream
parks, and mean and maximum time from runnable or wakeup to dispatch. The
four-CPU fixture combines file reads, TCP traffic and EL0 timers. It checks
worker participation and that pages, open files, and claims return to baseline
after workers park, resume and stop.

The debug-memory build rejects attempts to block while the CPU holds an SMP
lock and reports VFS lock rank violations. The `iolockcheck` test exercises
inversion rejection and blocking diagnostics.

Cold OurFS v7 reads and mutations still go through the boot CPU. The current
block backend uses a single synchronous request buffer, and v7 stages allocator,
inode and directory changes alongside journal preparation. Issuing separate
inode operations in parallel requires request-owned buffers and transaction
isolation across those shared metadata updates.

## Shared-address-space threads

An ordinary foreground process can create up to three joinable threads
within the existing foreground slot and page budgets. Each thread has
its own scheduler context, FP/SIMD state, `TPIDR_EL0` value and four-page
demand-backed stack with a guard page. The threads share the leader's
address-space root, ASID and mappings. The boot CPU publishes mapping
changes after all user slices return to their kernel roots.

`uos_thread_create(entry, argument, thread_pointer)` starts a C function
on a 16-byte-aligned stack. The argument arrives in `x0` and a runtime
trampoline in `x30` exits with the function's return status.
[AArch64 procedure call standard](https://github.com/ARM-software/abi-aa/blob/main/aapcs64/aapcs64.rst)

`uos_getpid` gives all members the leader's PID. `uos_gettid` returns the
calling context's ID. The leader uses `uos_thread_join(tid)` to collect
each status once and release the stack. A guard fault returns status 125
to the joiner. A leader that exits or is cancelled stops and collects its
threads before the process slot is reused. Process and thread IDs occupy
the same namespace and use their own wait calls.

Workers can yield, sleep, read scalar process information, and wait or
wake on [shared words](user-memory.md#shared-word-waits). The group shares
its numbered descriptor table and file offsets. A worker can open or
close entries through the numbered API and block on descriptor readiness
with its own wait state. Timed legacy channel calls and terminal control
remain leader operations. The leader manages VM operations. Stack ranges
stay reserved through join. Fork and exec require joining all threads.
The `uos_clone` runtime wrapper selects the shared address space,
descriptor table and thread group explicitly.
The `Threads` QEMU suite exercises shared mappings, thread identities,
FP/SIMD contexts, stack guards, joined faults and owner teardown.
## Four-core I/O and resource qualification

VFS worker operations may take a cursor lock followed by a namespace
lock. Local stream queues use an independent socket lock. A worker
must return to the syscall broker before switching between these
paths. Debug builds diagnose an inversion with both lock names.
`iolockcheck` deliberately attempts the inverted acquisition.

Resource groups charge each address space for its resident and swapped
mappings, page tables and process context. A fork adds a mapping charge
even when a copy-on-write page shares its backing with the parent.
Queued asynchronous I/O charges pins to the submitting task and each
ancestor group until completion or cancellation. The
`UOS_CGROUP_VM_INFO` query reports resident and swapped mmap entries,
unique resident mmap backing within the subtree, pins, total charged
pages, and evictions for the subtree's requests. Unique backing excludes
the page tables and legacy image. Shared backing across sibling groups
can appear in both reports.

Proactive reclaim tries at most one eviction on the first touch of an
anonymous page within the requesting group's address spaces. Swap-in
does not proactively evict another page. If an allocation cannot get a
physical page, it may reclaim outside the group. Reclaim never
discounts the requester's mapping charge.

`UOS_CGROUP_PRESSURE_INFO` reports per-group watermarks, local reclaims,
reclaims outside the requesting group, and quota refusals. Its last eight
events are indexed by `(sequence - 1) % UOS_PRESSURE_HISTORY`. Reclaim counts
describe the requesting group and its ancestors. A global fallback event
with zero pages records an unsuccessful scan. A quota event with zero pages
denotes refusal before a mapping or its page tables were created.

Numbered descriptor `fsync` requests run through a 16-entry queue on the
AArch64 syscall broker. The broker serves the least recently served group
first and keeps FIFO order within a group. `UOS_CGROUP_WRITEBACK_INFO`
reports current and peak reservations, completion and cancellation
counts, and maximum queue and sync times. Queue saturation returns
`EAGAIN`. Completion, failure, and cancellation each release the slot.
The underlying file sync retains its existing durability and error
semantics. The legacy whole-volume `sync` call is still synchronous.

`smpio` reports block and network dispatch separately. Each device class
rotates through eligible workers. The boot CPU handles a completion when
there are no eligible workers. Tests run concurrent writeback and TCP,
park one worker, reconcile completion counts on the others, and retain
128 idle and loaded shell-latency samples. The Windows TCG gate uses
reference 25 ms p50, 50 ms p95, and 75 ms p99 ceilings with all workers
online. Hosted Windows CI uses an independent idle measurement to allow
for shared-host scheduling overhead. It scales each ceiling by the ratio of
the idle median to 15 ms, bounded between 1 and 1.5, and reports both reference and calibrated
results. The parked case checks completion ownership and reports its
latency separately. Reports compare the percentiles with idle and a matching earlier
loaded run. Slow samples record
which worker phases overlap them. Overlap is evidence of concurrent
work and does not establish the cause of a stall by itself.

The Windows userland gate runs `scripts/test-kernel-soak.py` after the
pressure suite. It warms the guest, then checks exact resource baselines
after each cycle of supervised TCP restarts, subprocess failures, forks
and mapping teardown. An unexpected change fails the gate and retains the
per-cycle resource report, UART and available flight trace.

Use `python scripts/test-kernel-soak.py PATH_TO_IMAGE --overnight` for the
eight-hour four-core profile, or `--duration-seconds 60` for a short rehearsal.
Use an image built with the matching `PERF.ELF`. The mixed run combines
service restarts, TCP echo, bulk and small file writers, shell launches and
VM pressure. The JSON report checkpoints elapsed time, worst stalls and
high-water marks. TCP admission time includes waits for slots retained
in TIME_WAIT. A failed run records the observed resource diff and, if
the guest is responsive, its flight trace.

## Worker metadata, wait cancellation and lock diagnostics

AArch64 workers can copy regular numbered-descriptor metadata through
`uos_nfd_fstat` and inspect canonical RAMFS paths under `/tmp`. File metadata
uses the description cursor lock. Path metadata uses the same namespace lock
as RAMFS mutation. Descriptor installation and namespace changes outside the
worker subset are brokered at a slice boundary. Noncanonical paths, alternate
mount roots, symlinks and user buffers that need fault handling use the broker.

A sibling in the same address space can call `uos_thread_cancel_wait(tid)`.
An active descriptor wait completes with `UOS_EINTR` and releases its wait
state. The caller receives `UOS_EAGAIN` when the sibling has no cancellable
wait. A poll waiting on a descriptor that closes reports hangup and error for
the original generation. A subsequent poll observes the replacement.

An AArch64 `-DebugMemory` build exposes `lockdep` and `lockdepcheck`. It
records acquisition edges for the heap, physical pages, file cursor, VFS
namespace and socket I/O lock classes. The bounded graph and held-lock tracking
are compiled out of release builds. `lockdepcheck` exercises both orders in
two isolated synthetic classes and verifies that the second order forms a
cycle. `lockdep` reports observed cycles and tracking overflow.

`scripts/test-worker-io.py` compares canonical and brokered stat calls on four
CPUs, checks wait cancellation and descriptor reuse, and exercises the debug
graph under worker and storage load. Timing samples are reported per CPU.
