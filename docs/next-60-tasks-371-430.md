# OurOS reliability and general-purpose platform roadmap

## 371–380 · Reliability and performance

| ID | Task | Acceptance |
| --- | --- | --- |
| 371 | Strengthen CI replay identity. | Match source inputs, fixture, kernel, QEMU executable, compiler and host capacity. Detect changes during the run. |
| 372 | Preserve independent test outcomes after harness failures. | Retain a failed case report, continue collecting sibling results, and clean up Windows guest descendants. |
| 373 | Recover diagnostics after interrupted log writes. | Preserve the original error and last valid command when a partial JSONL record is present. |
| 374 | Reduce small-object allocator search costs. | Build a group occupancy bitmap in one pass, preserve first-fit reuse and avoid repeated object-table scanning for every slot. |
| 375 | Expose allocator integrity diagnostics. | Check run geometry, overlap, accounting, object membership and duplicate pointers without touching user allocations. |
| 376 | Qualify provider resize paths. | Check page growth, shrink, zeroed growth, blocked in-place resize fallback and model invariants. |
| 377 | Checkpoint kernel soak evidence. | Record input identities, initial and warmed resource counts, page accounting and each completed cycle. |
| 378 | Repeat storage and crash recovery. | Rehearse transient and persistent VirtIO failures, reboot and read-only crash recovery on private disks. |
| 379 | Gate worst-sample latency regressions. | Compare matching benchmark configurations and reject malformed sample evidence or a slowdown above the explicit threshold. |
| 380 | Integrate reliability regression gates into CI. | Run the diagnostics and metric regressions, allocator host checks and repeated recovery with retained artifacts. |

The first ten tasks strengthen the existing test and runtime paths without
changing the syscall ABI. The allocator preserves its limits and context
layout. The worst-sample gate uses the observed maximum elapsed time, which
is appropriate for the current small release benchmark sample sets.

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-user-allocator.ps1
python -m unittest discover -s tests -p reliability_test.py
python scripts/test-ci-repeat.py recovery build/ci-fixture/work.img --output build/recovery-repeat --timeout 180
python scripts/test-kernel-soak.py build/ci-fixture/work.img --cycles 3 --output build/soak-rehearsal
python scripts/release-metrics.py build/release-download build/compare.json --baseline build/prior-release --max-slowdown-percent 10 --max-worst-sample-slowdown-percent 20
```

Use a matching benchmark environment and workload when gating latency.
Retain both reports. The QEMU tests cover emulated driver and process
behavior. Physical endurance and hardware power-loss acceptance remain
pending under the previous release qualification plan.

### Local verification

- Native allocator model and provider tests passed with GCC and Clang
  AddressSanitizer/UndefinedBehaviorSanitizer.
- The rebuilt AArch64 HEAPCHK application passed allocation and resize
  checks in QEMU. RV64 and x86_64 target build and smoke suites passed.
- Three four-CPU soak cycles retained the warmed resource baseline.
- Two recovery cycles passed, followed by two cycles in a matched replay.
  Both runs retained matching fixture and source identities.
- The diagnostic regression tests passed. The worst-sample gate passed
  against identical historical release reports and rejected a synthetic
  worst-sample regression with an unchanged median.
- Documentation, frozen syscall ABI, release and CI regression checks passed.
  Hosted workflow results and fresh release performance measurements are pending.

## 381–385 · Memory management and scheduler integrity

| ID | Task | Acceptance |
| --- | --- | --- |
| 381 | Expose buddy fragmentation telemetry per pool and order. | The `pageaudit` monitor command reports the free-block distribution, largest available buddy order and backing free-page counts. |
| 382 | Validate physical allocator consistency. | Audit free-list links, alignment, pool ownership, nested heads, bitmap coverage and accounting. Reject corrupt fixtures while preserving the caller output. |
| 383 | Preserve memory reclamation when limits decrease. | An over-limit group can shrink existing charges and release pages. Growth still respects the limit and refusals saturate. |
| 384 | Make scheduler utilization arithmetic overflow-safe. | Preserve the exact fixed-point load ratio for 64-bit counter ranges and retain the existing exponential averaging policy. |
| 385 | Improve dispatch when flexible work blocks a pinned task. | Repair a vacant eligible lane by moving one flexible selection and dispatching waiting pinned work; reject invalid CPU mask bits and tolerate queued affinity changes. |

Buddy telemetry describes the physical buddy lists under the PMM lock.
Per-CPU magazine pages are accounted as allocated in that view. The manual
audit walks managed memory and is intended for quiescent diagnostic use.
The scheduler repair is bounded by the four existing execution lanes.
The normal FIFO, deadline and inherited-priority selection remains the
initial selection policy. The repair uses the existing eligibility rules.

### Verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-memory.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-process-state.ps1
python scripts/test-qemu-scheduler.py build/ci-fixture/work.img
```

### Local verification

- Native memory, process-state and concurrency-model suites passed, including
  corrupt allocator metadata, lowered page limits and scheduler reference checks.
- A four-CPU AArch64 QEMU guest verified allocation, trimming and release against
  the buddy histogram, then repeated the accounting checks during SMP teardown.
- The I/O pressure suite passed 100 worker park cycles with queued I/O, pin
  limits and pre-OOM reclaim. Three kernel soak cycles passed.
- RV64 and x86_64 builds and target smoke suites passed. Hosted CI and physical
  hardware verification remain pending for this change.

## 386–390 · Memory reclamation and multiprocessing

| ID | Task | Acceptance |
| --- | --- | --- |
| 386 | Batch shared-mapping writeback translation maintenance. | After successful storage synchronization, rearm writable aliases with one TLB synchronization per writeback batch. Errors retain dirty state and allow retry. |
| 387 | Bound the clock reclaim scan and validate memory access hints. | Visit each leaf range once per scan, preserve a newly aged page until a later scan, and reject out-of-arena access hints. |
| 388 | Protect futex and priority-inheritance wait queues. | Track intrusive waiter ownership, reject removal from another queue, preserve FIFO order and reject unaligned private futex words. |
| 389 | Fill idle CPU lanes through affinity chains. | Find the shortest eligible reassignment chain while retaining selected tasks and existing scheduling policies. Verify dispatch cardinality against an independent reference. |
| 390 | Harden SMP memory lease lifecycle. | Reject invalid worker masks and active-worker reclamation, restrict cleanup to acknowledged participants, and verify allocation and release across worker parking and restart. |

The changes use the existing quiesced address-space broker and four-lane
scheduler. The writeback batch completes its translation synchronization before
returning to EL0. The SMP memory test retains unacknowledged leases until the
worker is confirmed quiescent. The syscall ABI and on-disk formats are preserved.

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-user-mmu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-process-state.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-concurrency-model.ps1
python scripts/test-qemu-scheduler.py build/ci-fixture/work.img
python scripts/test-v7-workload.py build/ci-fixture/work.img --host-compiler C:/msys64/mingw64/bin/gcc.exe --cuts 1
```

### Local verification

- Native VM and process-state regression suites passed with GCC and Clang
  AddressSanitizer/UndefinedBehaviorSanitizer, including failed
  writeback retry, wraparound reclaim, queue ownership and all 65,536 four-task
  affinity combinations compared to maximum dispatch cardinality.
- The concurrency model passed 30 native schedule replays and the exhaustive
  state comparisons.
- Four-CPU QEMU passed the memory lease tests with three, two and three
  secondary workers, buddy integrity checks, EDF, PI and final resource cleanup.
- The QEMU shared-mapping test crossed the 32-page dirty budget with 34 pages,
  checked the persisted hash after restart, and passed concurrent-write crash
  recovery and offline filesystem validation with one abrupt stop.
- The fresh CI-style v5 image passed the low-memory QEMU suite with huge-page
  isolation, RAM and disk eviction, encrypted compressed swap, OOM recovery,
  disk-slot draining and resource restoration.
- AArch64 QEMU and both Pi 5 UART profile kernels built successfully. The
  documentation evidence, frozen syscall ABI and CI regression checks passed.
- Hosted CI and physical hardware verification remain pending for this change.

## Subsequent phases

| Range | Focus |
| --- | --- |
| 391–400 | Hardware drivers, ACPI and laptop power management |
| 401–410 | Networking, wireless and network boot |
| 411–420 | Desktop, graphics and application ecosystem |
| 421–430 | Security, installation, recovery and release qualification |
