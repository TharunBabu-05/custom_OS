# OurOS reliability and general-purpose platform roadmap

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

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

## 391–395 · PC ACPI fixed hardware and power diagnostics

| ID | Task | Acceptance |
| --- | --- | --- |
| 391 | Extend FADT fixed-register discovery. | Read PM1a and optional PM1b event/control blocks from legacy or extended fields, with size checks before decoding each extended descriptor. |
| 392 | Report firmware power capabilities. | Show the SCI, hardware-reduced flag, low-power S0 advertisement and readable SCI_EN state. Suppress legacy fixed blocks on hardware-reduced systems. |
| 393 | Validate System I/O descriptors before register access. | Reject mismatched address spaces, widths, offsets, access sizes, alignment and port ranges. |
| 394 | Handle repeated fixed power-button events. | Acknowledge latched status across the supported event banks, report two successive injections, and preserve unrelated event-enable bits during shutdown. |
| 395 | Verify the ACPI PM timer. | Read the validated port using a bounded probe, handle 24-bit and 32-bit wraparound, and report whether the counter advances. |

The x86_64 UEFI reference polls fixed power-button status at the shell. Low-power
S0 reporting describes the firmware advertisement. Battery, AC adapter, lid,
AML/EC operation, and hardware suspend/resume remain pending. The register
definitions follow the ACPI 6.5 specification.

- [ACPI fixed hardware registers](https://uefi.org/specs/ACPI/6.5/04_ACPI_Hardware_Specification.html)
- [ACPI FADT fields](https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html)

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-fdt.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-x86_64.ps1 -Test -TestIntel
python scripts/test-portability-profiles.py laptop --image build/x86_64-virt/OurOS-QEMU-x86_64-root.img --output build/tasks391-laptop
```

### Local verification

- GCC and Clang ASan/UBSan passed the ACPI fixtures for legacy and extended
  registers, hardware-reduced platforms, invalid I/O descriptors and timer wrap.
- The x86_64 UEFI laptop reference reported SCI 9 and an advancing 24-bit PM
  timer, acknowledged two power-button events, retained PS/2 and serial input,
  and shut down cleanly. The optional PM1b bank is covered by host fixtures.
- AArch64 UEFI boot, ACPI enumeration, EL0 shell and power-off passed.
  Documentation evidence, syscall ABI and CI fixture regression checks passed.
- Hosted CI and physical laptop verification are pending for these changes.

## 396–400 · PC input, timer calibration and console idle

| ID | Task | Acceptance |
| --- | --- | --- |
| 396 | Discover the i8042 from the FADT boot architecture flags. | Honor an explicit UEFI presence or absence flag and preserve serial input. Legacy PIC-based firmware without the field and the Multiboot reference retain polling-only input. |
| 397 | Decode translated PS/2 input in a testable driver. | Handle independent Shift keys, Caps Lock, keypad Enter and slash, multipart keys, and receive errors without emitting stray characters. |
| 398 | Calibrate x86 scheduling and timekeeping against the PM timer. | Derive the LAPIC reload and TSC rate from a bounded ACPI timer measurement, with the legacy calibration as fallback. |
| 399 | Use interrupt-driven idle in the x86 console wait loop. | Halt between periodic timer interrupts while continuing to service network polling and detect power-button and input events. |
| 400 | Qualify keyboard and serial-only UEFI operation. | Exercise Q35 with the i8042 enabled and disabled. Verify PS/2 modifier and keypad input, two power-button events, serial input after idle and clean shutdown. |

The CPU idle wait retains initialized devices. Hardware suspend/resume, battery,
AC adapter and lid support still need AML/EC integration and physical validation.
Older UEFI firmware that omits the i8042 flag retains keyboard polling on
legacy PIC-based systems. The Q35 reference supplies the flag for both
controller configurations.
[ACPI IA-PC Boot Architecture Flags](https://uefi.org/specs/ACPI/6.5_A/05_ACPI_Software_Programming_Model.html)

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-fdt.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-x86_64.ps1 -Test -TestIntel
python scripts/test-qemu-platform.py uefi-pc
python scripts/test-portability-profiles.py laptop --image build/x86_64-virt/OurOS-QEMU-x86_64-root.img --output build/tasks396-laptop-check
```

### Local verification

- GCC and Clang ASan/UBSan passed the ACPI and PS/2 host regressions.
- The x86-64 build and QEMU smoke suite passed legacy, Intel NIC, UEFI and
  persistent storage checks. Both `pc` and `q35` UEFI removable-media boots passed.
- The Q35 laptop test passed PM timer calibration, Shift and keypad input,
  two power-button events, and interrupt-driven idle. With the i8042 disabled,
  the same fixture accepted serial commands after idle and shut down cleanly.
- AArch64 UEFI, documentation evidence, frozen syscall ABI, and CI fixture
  checks passed. Hosted CI and physical laptop testing remain pending.

## 401–405 · DHCP acquisition and lease continuity

| ID | Task | Acceptance |
| --- | --- | --- |
| 401 | Request renewal and rebinding timers during DHCP discovery and selection. | Advertise options 58 and 59 in the parameter request list. Verify complete Ethernet, IPv4, UDP and DHCP bytes against independent vectors. |
| 402 | Use the first successful DHCPREQUEST as the initial lease time origin. | VirtIO, Pi Ethernet and Wi-Fi share the same timestamp. A retransmission preserves that origin, and an expired ACK cannot activate a lease. |
| 403 | Handle deferred sends during DHCP acquisition. | Pace retries and discard early replies to a transmission that never completed, while retaining replies tied to an earlier completed send. |
| 404 | Handle infinite DHCP leases consistently. | Keep the address eligible for use without an automatic expiry or renewal. Bound a manual renewal attempt to three minutes and report infinite remaining time. |
| 405 | Keep lease renewal scheduling correct across counter rollover. | Use elapsed time for retry delays, preserve T1 and T2 behavior, close expired exchanges, and exercise a DHCP-configured interface in the QEMU network-boot suite. |

Lease timing follows [RFC 2131, sections 3.3 and 4.4](https://www.rfc-editor.org/rfc/rfc2131.html#section-4.4.5).

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-wifi.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-network-boot.py build/ci-fixture/work.img --output build/tasks401-network-boot
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target rpi5 -Console header -KeepBuildFiles
```

Use a fixture built with the current shell applications. An older fixture can
contain a firewall executable that predates the `secondary` interface option.

### Local verification

- The GCC Wi-Fi host suite and Clang ASan/UBSan DHCP checks passed, including
  16 wire-vector sets, 10,000 receive mutations, deferred sends, clock rollover,
  and finite and infinite lease timing.
- The Pi 5 header-UART and AArch64 QEMU kernels built successfully.
- The QEMU VirtIO guest acquired `10.0.2.15` through DHCP, synchronized UTC over
  the leased interface, and passed the reboot and firewall-persistence checks.
- The two-uplink QEMU suite passed IPv4 failover, socket continuity, primary
  recovery and IPv6 path-MTU handling.
- Documentation, syscall ABI, CI fixture and wired DHCP evidence checks passed.
  Hosted CI and physical Pi 5 Ethernet and Wi-Fi checks remain pending.

## 406–410 · Dual-stack DNS and resolver continuity

| ID | Task | Acceptance |
| --- | --- | --- |
| 406 | Preserve the shortest DNS resource-record lifetime. | Use the minimum TTL across an address RRset and duplicate CNAME records. Reject an address and CNAME at the same owner, even when the address is unusable. |
| 407 | Cache direct negative answers with an SOA lifetime. | Cache empty-answer NXDOMAIN and NODATA responses with a matching authority SOA, bounded to 300 seconds. |
| 408 | Extend the per-interface resolver cache to IPv6 answers. | Store full AAAA addresses, distinguish A from AAAA and share direct NXDOMAIN across both query types. Preserve resolver and route-generation isolation. |
| 409 | Harden cache replacement and time accounting. | Expire entries using elapsed milliseconds across wraparound. Replace contradictory cached answers and invalidate stale entries on a zero-TTL response. |
| 410 | Expose and verify AAAA resolution on VirtIO networking. | Add `qnet dns6 NAME [SERVER [PORT]]`, report full IPv6 answers, and exercise separate A/AAAA cache hits and negative results through an independent resolver. |

The DNS monitor queries AAAA over the existing IPv4 resolver transport, with
the existing TCP fallback for UDP truncation. The resolver uses the bounded
cache and current route selection. Physical wireless and firmware PXE remain
pending. DNS lifetime and negative-answer handling follow [RFC 2181](https://www.rfc-editor.org/rfc/rfc2181.html#section-5.2)
and [RFC 2308](https://www.rfc-editor.org/rfc/rfc2308.html#section-5).

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-dns.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-net-protocols.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-uplink.py build/ci-fixture/work.img --output build/tasks406-uplink
```

### Local verification

- GCC and Clang ASan/UBSan DNS and network protocol suites passed, including
  15 independent wire-vector sets and 12,000 guarded DNS mutations.
- QEMU passed independent A and AAAA resolution and cache reuse, type-specific
  NODATA, shared NXDOMAIN, resolver isolation across uplink failover, IPv6
  path-MTU handling and socket cleanup. Reference-server query counts matched.
- The AArch64 QEMU and Pi 5 header-UART kernels and the DOH application built
  successfully. The documentation evidence, syscall ABI and CI fixture checks
  passed. Hosted CI and physical networking verification remain pending.

## 411–420 · Desktop, graphics and application ecosystem

| ID | Task | Acceptance |
| --- | --- | --- |
| 411 | Harden rectangle intersection and damage geometry. | Extreme signed coordinates and negative extents produce safe clipped rectangles. |
| 412 | Validate tile damage against the current display dimensions. | Reject overflowing bounds and discard stale columns outside the active grid. |
| 413 | Bound widget layout and scrolling arithmetic. | Reject invalid menu dimensions and handle extreme scroll positions without overflow. |
| 414 | Validate vector paths before clipping. | Malformed paths fail even when fully offscreen, and missing drawing callbacks are rejected. |
| 415 | Harden software 3D surface validation. | Null surfaces are rejected, and cube projection uses wide intermediate arithmetic. |
| 416 | Validate shared application surfaces before mapping. | The compositor accepts a transferred file only when its length matches the GUI surface. |
| 417 | Improve window focus and taskbar layout. | Reserve space for the launcher and all four tabs, and redraw the previous focus when a window opens. |
| 418 | Improve pointer capture and event delivery. | Route content drags to their original window, consume decoration drags and coalesce consecutive motion events with unchanged buttons. |
| 419 | Improve typed clipboard interoperability. | Bound text reads, validate responses, retain file-path MIME in headless mode, and accept legacy text responses. |
| 420 | Improve application continuity and dialogs. | Maintain heartbeats during input, signal closure when the compositor disappears, and require an existing file in the open dialog. |

### Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-desktop-graphics.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-devices.py --only ourgui --image <current-image>
```

### Local verification

- GCC and Clang ASan/UBSan desktop graphics suites passed the guarded
  rasterization, UTF-8, damage, extreme rectangle, tile, widget and vector cases.
- The AArch64 QEMU and Pi 5 header-UART kernels and GUI applications built.
- Live QEMU passed file and PTY window display, exclusive title focus, minimize
  and restore, pointer move and resize, keyboard routing and viewer cleanup.
- The headless native GUI check passed the typed file-path clipboard round trip,
  rejection of an unterminated copy, shared text transfer between two clients,
  zero exit statuses and zero remaining open files.
- The evidence index (199 captures), frozen syscall ABI and CI fixture regression
  checks passed. Hosted CI and physical Pi 5 graphics verification remain pending.

## 421–430 · Security, installation, recovery and release qualification

| ID | Task | Acceptance |
| --- | --- | --- |
| 421 | Isolate credential transitions. | Reject login while sibling threads or isolated namespaces are active; demonstrate successful login after joining the sibling. |
| 422 | Preserve audit attribution and counters. | Coalesce firewall events only for identical process and account identities; saturate aggregate lost-event counters. |
| 423 | Harden encrypted backup processing. | Wipe transient key material, bound file geometry and reject input timestamp or length changes before publishing authentication-verified output. |
| 424 | Publish verified whole-image backups and restores atomically. | Detect source drift, reject malformed backup geometry and leave no destination on failed digest or filesystem verification. |
| 425 | Protect signed installation target geometry. | Reject primary and backup GPT headers on the selected disk before any write. |
| 426 | Verify installer readback publication. | Reserve a staged capture before writes and publish it only after flushing and checking the exact signed image digest. |
| 427 | Bind staged upgrades to source and candidate image hashes. | Verify the original image copy and check source identity and timestamps before publishing the staged candidate. |
| 428 | Validate logical recovery records and slot metadata. | Validate shared manifests, bound selected record expansion to target capacity and reject invalid migration modes. |
| 429 | Strengthen offline release and CI qualification. | Reject unsafe or colliding archive paths, bind CI evidence to independently verified sidecars, require all supported target checks and verify benchmark medians against samples. |
| 430 | Strengthen release promotion. | Require all independent reports, valid SDK identity, ordered unique two-version boot captures, correct installation transport/profile and independent daily-use operators. |

### Verification commands

```powershell
python -m unittest discover -s tests -p "*_test.py"
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-installer.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-security-phase300.py
python scripts/test-qemu-security.py <current-v5-image>
python scripts/test-pi5-installation.py <pi5-archive> <manifest> --host-compiler <gcc> --output build/tasks421-install
python scripts/test-platform-installation.py aarch64 --archive <archive> --manifest <manifest> --kernel <kernel> --host-compiler <gcc> --output build/tasks421-platform
python scripts/test-pi5-recovery.py <standard-image> --host-compiler <gcc> --output build/tasks421-recovery --only rebuild
```

### Local verification

- The complete Python regression suite passed all 55 tests, including GPT
  refusal, failed backup publication, SDK path collisions, incorrect CI
  artifact identities, invalid benchmark medians and duplicated boot evidence.
- GCC and Clang ASan/UBSan installer tests passed. The sanitized parser
  corpus completed 4,800 deterministic mutations.
- The AArch64 QEMU and Pi 5 header-UART kernels built successfully. QEMU
  verified the sibling-thread login refusal and subsequent authenticated login,
  signed sandbox and key policies, password recovery, the restricted LAN,
  persistent audit verification and replayed boot measurements.
- The signed Pi 5 installation, exact readback, factory reset and rebuilt
  A/B recovery passed against disposable image fixtures. An encrypted
  whole-image backup restored to an identical SHA-256 digest. The AArch64
  signed staged upgrade passed tamper rejection, interrupted staging, candidate
  and fallback boots, and matching source/candidate hash assertions.
- The SDK inventory was rebuilt and inspected, and the four historical
  release archives and matching SDK passed independent offline validation.
- Documentation counts (169 applications, 143 syscall IDs), the frozen ABI,
  compatibility catalog, evidence index (199 captures) and fixture checks passed.

Hosted CI and physical installation, upgrade, recovery, HDMI and independent
daily-use qualification remain pending. Promotion requires the corresponding
exact-candidate reports.
