# OurOS implementation plan, tasks 86–125

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

**Baseline** · December 14, 2026 · `6e74d67`

This phase follows [tasks 46–85](next-40-tasks.md). The latest release matrix
passed on AArch64, RV64 and x86_64 QEMU, with a separate emulated Pi 5 signed
A/B result. Older Pi captures established physical A/B behavior. The latest
candidate still needs a physical run. Start with release diagnostics and
file lifetime work. Hardware acceptance can proceed whenever the required
equipment is available.

## Batch 18 · Release provenance and diagnosable failures

Extend the existing [release workflow](../../.github/workflows/verify.yml) and
manifest tools. Use the current ZIPs as compatibility fixtures.

| ID | Task | Acceptance |
| --- | --- | --- |
| 86 | Put versioned SDK ABI notes in newly built executables and shared libraries. | All three targets accept current SDK binaries. A library built for a different SDK ABI on the same architecture fails independently of the boot volume marker. The manifest verifier still reads older release schemas. |
| 87 | Bind each release archive to its SDK and toolchain inputs. | The manifest records SDK and compiler identifiers, relevant build options, and input digests. The summary rejects an SDK from a different build even when its architecture matches. |
| 88 | Generate a compact failure bundle per release job. | Deliberately failing build, boot, and acceptance fixtures each preserve the failed step, exact build or QEMU command, exit status, stderr, and available UART output. A missing artifact is reported separately. |
| 89 | Add comparable benchmark profiles and historical comparisons. | Reports show common workloads separately from target-specific metrics. The comparator handles incompatible QEMU versions, CPU counts, workload sizes, and missing values, and flags configured regressions on stable fixtures. |
| 90 | Add an offline verifier for the full release set. | A clean workspace validates the SDK and all four candidate archives together. A swapped archive, missing sidecar, or manifest from a different revision fails with the affected target named. |

Do 86–87 before 90. Use 88–89 on the remaining batches.

### Release tools

Schema-three manifests check each native boot executable and shared library
for an OurOS note in a read-only ELF load range. The descriptor contains the
note format, SDK version and syscall ABI version. This also covers the compact
shell ELF used on Pi 5. Schema-one and schema-two manifests remain readable
for the upgrade fixtures. The note is checked by the release verifier.

The build record in each boot slot names the target, build profile, compiler
and linker versions and hashes, source revision, and digests of the build
inputs and SDK files used for that target. An SDK archive must match the
source snapshot and the common and per-target SDK files from all four ZIPs.
The verifier works on regular ZIPs and their detached manifest sidecars.

Keep one release ZIP and sidecar per target in the verification directory or
its subdirectories. Pass the corresponding SDK explicitly. Both commands
below work with the artifacts from one CI run.

```powershell
python scripts/verify-release-set.py build/release-download --sdk $sdk --report build/release-summary/release-set.json
python scripts/release-metrics.py build/release-download build/release-summary/benchmarks.json
```

To compare against an earlier run, pass its archived result directory as
`--baseline`. Add `--max-slowdown-percent 10` to fail on comparable medians
more than 10 percent slower. A changed QEMU version, CPU count, benchmark
version, workload size, clock or sample count is reported as incompatible.
Missing metrics and unsupported capabilities remain visible in the report.

A failed target keeps its result JSON, failure index, recorded command
arguments and available UART and stderr logs in its CI artifact. A missing
target artifact appears separately in the release matrix.

## Batch 19 · File identity and shared mappings

Start with the [worker VFS paths](../core-vm-smp.md) and
[OurFS v7 page cache](../ourfs-v7.md).

| ID | Task | Acceptance |
| --- | --- | --- |
| 91 | Give checked-v7 open files, mappings, and cache entries a stable inode identity. | Renaming an open file or replacing its old pathname keeps existing descriptors and mappings attached to the original inode. A new open sees the replacement. |
| 92 | Support unlink with outstanding v7 readers and mappings. | The old bytes remain readable until the final reference closes. Recreating the same name yields a separate inode. A restart with an orphan pending reclaims it, and fsck verifies allocation ownership. |
| 93 | Add inode-scoped writer serialization and atomic append on v7. | Concurrent writers using separate descriptors append complete records exactly once. Overlapping positioned writes follow documented ordering. Close, lock and out-of-space paths restore all references. |
| 94 | Allow safe truncate of a v7 file with shared mappings. | A shrink invalidates mapped pages past EOF, subsequent invalid accesses report a defined fault, and growing the file exposes zeroes. Tests race truncate, `msync`, and access on multiple CPUs. |
| 95 | Track writeback errors across descriptors and mapping aliases. | Injected I/O failures reach `fsync` and `msync` for the affected inode. Unrelated files can still sync where the mount remains writable. Recovery verifies acknowledged bytes and resource cleanup. |

Do 91 first. Use the lifetime rules from 92 before introducing 93–95.

The AArch64 QEMU capacity suite checks rename replacement, open unlink,
independent append descriptors, mapped truncate, and allocation recovery
after a cut with an open orphan. The scale suite injects a failed block
write and checks error delivery through both sync paths and a separate
descriptor. Filesystem mutations still use the existing boot-CPU broker.
An unknown durability outcome still fences the affected mount.

## Batch 20 · AArch64 worker I/O and scheduling

Use the existing brokered paths as a reference for semantics and diagnostics.

| ID | Task | Acceptance |
| --- | --- | --- |
| 96 | Add lock-order and blocking-context diagnostics to VFS and worker I/O. | Debug builds identify injected inversions and attempts to sleep while holding an IRQ-safe lock. Normal four-CPU I/O and the syscall ABI sweep pass. |
| 97 | Handle cold v7 reads with asynchronous block completion. | Two secondary CPUs issue cold reads on separate inodes while an EL0 CPU-bound job keeps running. Cancellation and transport reset release requests once. |
| 98 | Dispatch independent v7 mutations from workers while serializing journal publication. | Four-CPU QEMU records worker execution for separate files. Concurrent rename, write and unlink preserve inode lifetime, replay correctness, and lock order. |
| 99 | Remove boot-CPU retry from the empty/full pipe and local-stream wakeup paths. | Cross-CPU transfers park and wake through registered waiters. Closing an endpoint or replacing its descriptor wakes the right waiter and leaves no queued references. |
| 100 | Measure worker I/O latency under mixed foreground and background load. | A fixed workload records dispatch and wakeup latency, worker participation, and broker fallbacks. CPU, file, and memory counts return to baseline after affinity changes and worker park/resume. |

Do 96 before 97–99. Task 98 depends on 91–93. Use 89 for comparisons in 100.

The four-CPU worker fixture covers scheduler latency and resource restoration.
Eligible pipe and Unix stream waits resume their SVC on a scheduler lane after
readiness or peer closure. Descriptor replacement invalidates the old wait.
The debug build detects lock inversions and blocking under SMP locks. Cold v7
reads and journal mutations still use the boot CPU.

## Batch 21 · RV64 and x86_64 application parity

Share user-facing contracts across [RV64](../riscv64.md) and [x86_64](../x86_64.md)
and keep the architecture-specific trap and MMU paths independently tested.

| ID | Task | Acceptance |
| --- | --- | --- |
| 101 | Add mixed-descriptor waits on RV64 and x86_64. | The same SDK test waits on a pipe, TCP socket, and timeout. Readiness, close, descriptor reuse and interruption agree with AArch64 for the covered cases. |
| 102 | Add writable demand-paged v7 shared mappings to RV64. | Separate writers and readers share the same bytes, `msync` persists them after abrupt QEMU shutdown, and the resulting disk opens on AArch64. |
| 103 | Add writable demand-paged v7 shared mappings to x86_64. | The same suite as 102 passes on x86_64. A four-CPU remap and unmap case confirms that stale translations cannot reach released pages. |
| 104 | Port the verified HTTPS client to x86_64 with trusted time and entropy inputs. | OVMF and Multiboot guests fetch a fixed payload from a local TLS peer and reject bad hostname, unknown issuer, and unavailable trusted time. The release baseline records handshakes. |
| 105 | Stream large RV64 shell redirections into staged v7 files. | A pipeline redirects at least 1 MiB with bounded memory. Success publishes the exact bytes. Failure or interruption leaves the previous output intact and cleans up the staging file. |

Tasks 102–103 depend on 91 and use the same durability fixture. Tasks 101
and 105 can proceed while the VFS work is underway.

The mixed-poll fixture exercises pipeline stdin, numbered TCP sockets,
timeout, close and sequential descriptor reuse on RV64 and x86_64.
Concurrent replacement and interruption parity remain open. RV64 checked-v7
redirection uses a journaled anonymous inode and a 4 KiB output buffer.
Writable shared file mappings and verified x86_64 HTTPS remain open.

## Batch 22 · Network state and recovery

Use local QEMU fixtures for repeatable tests and keep physical uplink claims
in the Pi hardware batch.

| ID | Task | Acceptance |
| --- | --- | --- |
| 106 | Track route and resolver generations per interface. | DNS answers from one uplink expire or are invalidated when its lease or resolver changes. Simultaneous directly connected routes keep their own source addresses. |
| 107 | Add a two-uplink QEMU recovery fixture. | New connections use the preferred live route, use the surviving uplink during simulated loss, and return to the preferred route after recovery. Existing sockets on the lost path get a defined error and the other interface remains usable. |
| 108 | Implement IPv6 path-MTU handling for TCP and UDP. | A local reduced-MTU path completes TCP transfers and reports the documented UDP size error. Unrelated Packet Too Big messages leave existing path state intact. |
| 109 | Complete IPv6 address lifetime and duplicate-address handling. | Controlled router advertisements exercise tentative, preferred, deprecated and expired addresses. A duplicate blocks address activation and route selection chooses an eligible source. |
| 110 | Propagate transport backpressure through HTTPS and supervised services. | Slow readers and half-closed peers leave queues bounded and timeouts enforceable. Another client completes requests during the load, and teardown restores sockets and memory. |

Do 106 before 107. Use 107 for route-change regressions in 108–110.

Lease and resolver changes invalidate each interface's resolver cache and
abort stale in-flight netprobe DNS transactions. The dual VirtIO QEMU fixture
uses a secondary static NIC and an explicit simulated primary link loss.
IPv6 selects a preferred source first and falls back to a valid deprecated
source. UDP learns a lower path MTU only from a recent matching datagram
quote and reports `EMSGSIZE`. TCP segments already fit the IPv6 minimum MTU.
The HTTPS service caps request and shutdown waits at the service deadline.

### Physical follow-up for the network-recovery image

On December 14, 2026, the Pi verified USB slot A cold boot, PAN, EL0 I/O,
writable v7 and post-reboot readback. The separate Ethernet and WPA3 Wi-Fi
path tests passed TCP half-close. UHTTPD served a file from `/data` to Windows
over HTTP. The Pi completed the pinned TLS 1.3 encrypted echo over Wi-Fi.
Windows verified the HTTPS certificate and hostname and downloaded an ELF
with a SHA-256 matching the file on the Pi. Stock OpenSSH ran a command as
UID 1001 and GID 1002 with and without a PTY. The monitor reported zero
open files after both services stopped.
With Ethernet and Wi-Fi both online, the Pi selected Ethernet for an
off-subnet route and Wi-Fi for the directly connected peer. The wired T1
renewal completed once and refreshed the remaining lease from 103 to 118
seconds.
Pulling Ethernet moved the default route to Wi-Fi, which completed a 16 KiB
TCP echo and half-close during the outage. Carrier returned automatically on
reconnect. The first DHCP attempt timed out with no replies. After restarting
the Windows fixture and running `ethdhcp up`, the Pi bound a fresh lease and
restored Ethernet preference. The wired route generation advanced from 5 to 8.
[UART and Windows excerpts for the network-recovery image](../../proofs/pi5-network-recovery-2026-12-14.txt)

| Pending physical check | Evidence needed |
| --- | --- |
| Same-destination TCP failover | Use a peer reachable through both uplinks to verify the old wired socket's error and a fresh connection to the same peer over Wi-Fi. The route switch, Wi-Fi traffic during the outage, and wired restoration after manual DHCP passed on the Pi. |
| USB keyboard and P1 regression on this image | Complete the keyboard reconnect checkpoint and the four syscall sweeps with SMP park, resume, and cleanup. The December 13 capture covers P1 on an earlier image. |
| Signed A/B lifecycle on this image | Commit A-to-B, boot B normally, then capture watchdog fallback from the uncommitted B-to-A trial and confirm the sentinel. The December 12 image already has physical coverage for that sequence. |
| Additional hardware | Physical v7 write and power-cut recovery for spare microSD and NVMe, standalone HDMI and USB input, and Pi Zero 2 W boot. |

Controlled IPv6 PMTU and SLAAC/DAD, two VirtIO NIC recovery, HTTPS
slow-reader stress, and expanded TLS interoperability are covered by host
or QEMU fixtures. Repeat with a physical peer if board-specific coverage of
those cases is required.

## Batch 23 · Service and package recovery

Extend the [SDK and package deployment](../storage-apps.md) acceptance path
beyond one application and one service.

| ID | Task | Acceptance |
| --- | --- | --- |
| 111 | Add signed package dependencies and version constraints. | The installer resolves a deterministic order for an application and its runtime package. Missing, incompatible, or cyclic dependencies fail before publication. |
| 112 | Make upgrades transactional across multiple dependent packages. | Cuts at publication boundaries recover a compatible old or new package set and retain user configuration. A restart can repeat the recovery safely. |
| 113 | Add reference-counted package library retention. | A running service can finish with its current shared library while newly launched processes use the installed version. Removal refuses live or installed dependents, then reclaims files after final release. |
| 114 | Add supervisor dependency and restart-budget tests. | Failed prerequisite health checks block dependents. Dependency recovery starts them in order, and repeated crashes reach a bounded restart limit without leaking resources. |
| 115 | Port and package upstream zlib with a persistent compression workload. | The pinned, licensed source runs applicable upstream tests on AArch64. A signed service compresses a fixture, reopens it after reboot, and returns the verified original hash. Portability results list each additional target explicitly. |

Do 111 before 112–113. Task 115 exercises delivery and recovery end to end.

Signed catalog tests cover exact dependency versions, missing and cyclic
dependencies, and three publication interruptions across a two-package
upgrade. Configuration and old or new versions are checked after each
restart. A running service retains its linked library across upgrade until
its final process reference is released. The signed zlib persistence test
covers AArch64. Its resulting file is reopened and decoded independently.
[Signed package tests](../../scripts/test-sdk-delivery.py) · [zlib service test](../../scripts/test-zlib-package.py)

## Batch 24 · Storage maintenance and interchange

Use regular images for interruption and repair tests. Retain a copy of the
source before any recovery fixture changes it.

| ID | Task | Acceptance |
| --- | --- | --- |
| 116 | Add resumable, read-only online OurFS v7 scrubbing. | A bounded scrub detects damaged data and extent paths, reports their file and block, and resumes between work slices while foreground I/O continues. |
| 117 | Add sparse-aware v7 image backup and restore tooling. | A restore preserves file contents, holes, hard links where supported, and supported ownership and modes. The tool verifies the copy independently and reports any metadata it cannot preserve. |
| 118 | Test near-full v7 behavior and automatic reclamation. | Allocation failures during append, reflink changes, and snapshot operations preserve older data. Once snapshots and pending orphans are reclaimed, the guest can reuse the released space and fsck agrees. |
| 119 | Add an on-disk feature compatibility matrix and gate. | Legacy, feature-7 and feature-15 images produce explicit read/write results on all three architectures. Unsupported features fail before any write. Supported formats retain data after cross-target handoff. |
| 120 | Test cross-OS `/exchange` round trips. | OurOS and an independent FAT32 reader/writer exchange long names, empty files, and multi-cluster payloads. Both FAT copies and payload hashes agree after remount. |

Task 118 uses orphan recovery from 92. Extend the existing v7 interchange
runner for 119 and use the exchange checker for 120.

The online scrub verifies in slices, and the offline backup checks the
entire restored image and its v7 metadata. Near-full tests exercise append,
reflink and snapshot failures followed by reclamation. The QEMU compatibility
gate covers all three architectures. The exchange test uses PyFatFS as an
independent reader and writer for long names, empty files and multi-cluster
payloads, followed by a mirror and allocation check.
[OurFS maintenance](../ourfs-v7.md) · [Exchange test](../../scripts/test-exchange-qemu.py)

## Batch 25 · Physical acceptance and release handoff

Keep this batch independent of the emulator schedule. Record missing equipment
as pending. Run destructive storage tests only on a named test device with an
explicitly approved backup or erase plan.

| ID | Task | Acceptance |
| --- | --- | --- |
| 121 | Qualify the current Pi 5 USB A/B image. | UART proves cold boot, healthy trial commit, and watchdog fallback. Each run records the firmware partition and mounted slot. The same v7 sentinel hash survives all paths. |
| 122 | Close physical Ethernet and Wi-Fi failover. | A paired host/UART capture shows both leases, preferred wired traffic, Wi-Fi traffic after cable pull, and wired preference after reconnect. Each run checks the source IP and a fresh TCP exchange. |
| 123 | Verify Pi 5 SD write and power-loss recovery. | A disposable microSD volume survives a controlled interruption and reopens with the expected last acknowledged write, matching digest and clean offline fsck. |
| 124 | Verify Pi 5 external NVMe write and power-loss recovery. | A spare NVMe and M.2 HAT complete namespace identification, write, flush and recovery. Post-reboot hashes and fsck agree and detach restores driver claims. |
| 125 | Capture standalone Pi 5 HDMI and USB input acceptance. | A 1080p monitor capture shows desktop output, keyboard and pointer interaction, and redraw after input reconnect. The UART log and final storage check match the archived test run. |

Start 121 on the existing USB test setup. Task 122 uses the emulator scenario
from 107. Tasks 123–125 can run independently as equipment becomes available.
The [current-image Pi 5 runbook](../pi5-release-handoff.md) gives the capture
sequence and offline checks for all five tasks. Prior Pi captures and QEMU
results establish regression baselines. Sign-off on this image requires
new physical captures.
Physical Zero 2 W acceptance remains on the
[hardware roadmap](../consolidation-roadmap.md).

## Batch delivery

The [next roadmap covers tasks 126–165](next-40-tasks-126-165.md).

Implement five tasks at a time. Use the task's acceptance column for sign-off
and record the revision, target, test result, and evidence path. Distinguish
host, QEMU, and physical results. Run the documentation and frozen ABI checks
at each implementation boundary. Build affected OS images, verify their ZIPs
and manifests, then remove temporary raw images once they are unnecessary for
flashing. Provide a commit message without task numbers. The repository owner
pushes the changes.
