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

## Subsequent phases

| Range | Focus |
| --- | --- |
| 381–390 | Memory management, process scheduling and multiprocessing |
| 391–400 | Hardware drivers, ACPI and laptop power management |
| 401–410 | Networking, wireless and network boot |
| 411–420 | Desktop, graphics and application ecosystem |
| 421–430 | Security, installation, recovery and release qualification |
