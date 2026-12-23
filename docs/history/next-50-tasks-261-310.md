# OurOS roadmap for tasks 261–310

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

**Status** · Proposed, December 19, 2026  
**Goal** · Develop the 1.0 preview into a reliable, installable daily-use system with a qualified Pi 5 hardware profile, stronger storage and runtime guarantees, useful desktop applications, and a supported developer ecosystem.

This plan follows [tasks 211–260](next-50-tasks-211-260.md). The preview candidate has physical UART evidence for authenticated setup, backup and restore, maintenance, restricted services, audit, crash recovery, signed A/B commit and watchdog rollback. The [preview handoff](../preview-handoff.md) records the remaining release gates. The latest workflow fixes still need hosted verification on the exact revision. Hardware-dependent acceptance can be completed when the required peripherals and spare media are available.

## Batch 53 · CI reliability and performance regression prevention

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 261 | Establish a fully green CI baseline and publish a machine-readable verification record for the exact commit. | All required jobs in `verify.yml` pass, including the four release targets, Windows QEMU groups, sanitizers, reproducibility and release summary. A failed or missing job blocks qualification. |
| 262 | Create a local CI replay entry point with the same job commands, fixture inputs and failure propagation as GitHub Actions. | Execute each workflow group from a clean workspace, select individual jobs for development, and compare the command inventory with the workflow. A deliberately failing command exits nonzero and retains its log. |
| 263 | Make verification dependencies and third-party source fixtures reproducible offline. | Build using a verified dependency cache with network access disabled. An absent or altered pinned dependency produces a specific preflight failure. Test documentation checks in a workspace with no `.dist` tools. |
| 264 | Standardize reliable QEMU command exchange and test guest readiness. | Send long commands across busy serial sessions, verify their complete echoes and completion markers, and inject slow input, guest exit and malformed output. Preserve prompts and report the first failure without losing UART evidence. |
| 265 | Establish a repeatable four-CPU performance reference and reduce shell, writeback and network tail latency. | Collect idle and loaded p50/p95/p99, CPU dispatch, queue and I/O timings under matching profiles. Investigate measured stalls, retain every run, and demonstrate improvements without changing the reference ceilings to accommodate regressions. |

### Batch 53 verification progress

- 261: `scripts/ci-baseline.py` records the exact hosted revision, run attempt, required jobs and verdict. Run 214 on `df20faf` finished with AArch64 release and Windows userland failures. Release qualification correctly failed. A local replay of the AArch64 build and extracted-release acceptance passed on the modified workspace, including prior-release upgrade and rollback. A successful hosted run remains required.
- 262: `scripts/replay-ci.py` reads commands directly from `verify.yml`, supports matrix selection and records each exit code and log. Documentation replay and the independent storage failure injection were exercised locally. Full clean-workspace matrix replay remains outstanding.
- 263: portable tool archives and Python wheels have pinned hashes. The inih and tree source fixtures are included in the repository. The portable tool bootstrap and all five Python dependencies passed offline cache verification and installation. Documentation and ABI checks passed in a source-only copy without `.dist`, and all three tree targets and extracted SDK samples built or ran with offline dependency mode enabled. The inih signed-service deployment, interruption recovery and library-retention tests passed in offline dependency mode. Full offline release qualification remains outstanding.
- 264: `ReleaseGuest.expect_command` requires the complete serial echo before accepting output. The removable-media QEMU check passed, and regression tests exercise malformed echo, missing completion and guest exit.
- 265: four four-host-CPU reference runs passed the existing 25/50/75 ms p50/p95/p99 ceilings. The final matching pair measured 21.786/25.636/35.364 ms and 22.094/24.502/38.345 ms. The first run in that pair observed 21.733 ms maximum writeback queue wait and 0.153 ms maximum sync time. Reports now include writeback queue wait and sync time, TCP admission and per-phase latency percentiles with comparison deltas. These measurements point to dispatch and completion scheduling as a larger contributor than the sync operation itself. A measured kernel-level reduction in latency remains outstanding.

For a local replay, run from a clean checkout with the portable tools and host compilers installed. Each job should have its own clean build directory and share an artifact directory with its dependency jobs. The replay uses preinstalled local tools for the hosted setup actions and records whether the checkout contains uncommitted changes.

```powershell
python scripts/replay-ci.py --list
python scripts/replay-ci.py --job documentation-evidence --output build/local-ci/docs
python scripts/prepare-ci-cache.py
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/setup-windows.ps1 -Offline
python scripts/prepare-ci-cache.py --offline
python scripts/replay-ci.py --job windows-fixtures --offline --artifacts build/local-artifacts --output build/local-ci/fixtures
```

Use the same artifact directory and run ID in a clean consumer workspace. Select `boot-platform`, `storage`, `userland`, or `network` with `--matrix` for `windows-qemu`, and `aarch64`, `riscv64`, `x86_64`, or `pi5` for `release-target`. The `release-summary` replay also needs a JSON map of dependency job results using `--needs`, with the same keys and `result` values as the hosted workflow. Offline replay uses `PIP_NO_INDEX` and the verified wheel cache. The full workflow includes networking tests that use local peer sockets.

```powershell
python scripts/ci-baseline.py --output build/local-ci/hosted.json
python scripts/test-io-pressure.py $image --only mixed --host-cpus 4 --output build/local-ci/pressure-1
python scripts/test-io-pressure.py $image --only mixed --host-cpus 4 --baseline build/local-ci/pressure-1/mixed-load.json --output build/local-ci/pressure-2
```

Set `$image` to a built verification disk and retain both reports. The kernel and fixture hashes identify each measurement. Matching environments are required for the comparison.

## Batch 54 · Pi 5 hardware qualification and drivers

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 266 | Implement and qualify HDMI EDID-based mode enumeration and real output-mode selection. | On a physical monitor, select a supported 1080p or lower mode, render a readable desktop, exercise keyboard and pointer input, and recover an invalid mode using timed rollback. Retain video and matching UART evidence. |
| 267 | Extend xHCI to qualified SuperSpeed USB mass storage and selected UAS devices. | Detect transport capabilities, transfer and flush data on marked spare media, recover a failed command with bounded teardown, and verify that USB2 BOT boot and HID devices remain operational. |
| 268 | Complete standalone microSD initialization and writable-media qualification. | Start without firmware-prepared card state, discover a supported SDHC/SDXC card, read and write a marked spare volume, and verify flush, removal and reboot recovery on the board. |
| 269 | Qualify physical PCIe NVMe boot-independent storage with queue recovery. | Enumerate a compatible endpoint, mount a marked spare volume, write and verify hashes, exercise bounded controller reset and interrupted-write recovery, and retain boot-drive integrity. |
| 270 | Implement Raspberry Pi HDMI audio playback with bounded PCM queues and device-state reporting. | Play a known PCM fixture, measure underruns and channel mapping, change volume, stop playback cleanly, and retain responsive desktop input. Publish supported audio formats and physical capture. |

### Batch 54 verification progress

| Task | Implemented | Remaining acceptance |
| --- | --- | --- |
| 266 | Firmware EDID query with bounded mailbox exchange, checksum validation, progressive detailed/standard timing and selected CTA video mode enumeration up to 1080p. | Native HDMI timing selection and timed mode rollback, actual Pi display/input evidence. |
| 267 | UAS advertisement detection while preserving BOT alternate selection. SuperSpeed BOT writable-durability checks use an explicitly USB3-only QEMU controller. | USB UAS command/data/status transport and qualified physical USB3 and UAS devices. |
| 268 | SDHCI base-clock-derived initialization divider, bounded close/reset and pin readback, marker-gated spare write/flush/readback/restore. | Physical card insertion, standalone power and cold startup, removal and reboot recovery. |
| 269 | Reset and re-identify NVMe queues on an unmounted controller, retaining original namespace/serial/capacity identity; marker-gated spare roundtrip. | Physical NVMe endpoint, controller recovery, mounted-volume and interrupted-write acceptance. |
| 270 | CTA stereo PCM capability reporting, bounded 192-frame stereo 48 kHz/16-bit IEC 60958 formatter with volume, channel order, status and parity checks. | HDMI MAI/DMA playback, PCM scheduling, underrun counts and physical audible output. |

The physical procedure is in [P2 platform acceptance](../p2-platform-acceptance.md).
The monitor diagnostics report their actual capability and do not qualify a
hardware feature solely from emulator or host results.

Local validation passed the Pi 5 and AArch64 kernel builds, mailbox/EDID/media,
USB descriptor/BOT/stall, SDHCI and NVMe host suites, the 199-capture evidence
check and frozen ABI check. The QEMU storage durability suite passed USB2 and
USB3 writes, flushes, process stops, removal, and remounts. It also passed
marked SD/NVMe roundtrips with the original image SHA-256 restored, NVMe queue
recovery, and both transports' interrupted-publication and replay cases.
The media QEMU suite passed the PCM block monitor command, HDA playback and
capture, VirtIO GPU, and Zero 2 W emulated SDHCI FAT32 boot.
The USB2 keyboard coexistence test passed storage selection, accessory
identification, unchanged storage inventory and byte-identical boot media.

## Batch 55 · Storage scalability and data protection

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 271 | Add filesystem capacity reservations for multi-step transactions. | A near-full volume reserves space and inode capacity before staging. Concurrent operations either complete atomically or fail before publication, and crash replay releases abandoned reservations. |
| 272 | Implement safe discard/TRIM with transport capability checks. | Reclaim only committed free extents, coalesce bounded requests, and verify that snapshots, reflinks and live allocations are untouched after interruption. Unsupported devices keep functioning without discard. |
| 273 | Add an opt-in transparent compressed-file format with migration guards. | Create, read, randomly overwrite and snapshot compressed files. Malformed chunks are rejected, checksums survive reboot, and older releases refuse incompatible features before writable mount. |
| 274 | Add online consistent backup streaming with a snapshot retention token. | Export a verified snapshot while writers continue, resume an interrupted transfer, release the retention token, and verify the restored namespace and hashes on another volume. |
| 275 | Add authenticated, encrypted backup archives and recovery-key handling. | Use a reviewed authenticated-encryption construction with versioned parameters and fail-closed verification. Wrong keys or tampered records fail before destination publication. Exercise backup, recovery and interrupted restore using test keys. |

### Tasks 271?275 implementation scope

| Task | Implementation |
| --- | --- |
| 271 | Multi-transaction directory snapshots preflight inode slots, inode-table growth and directory-index space before journaled staging. |
| 272 | `datatrim` validates v7 and issues bounded discard over committed free blocks on supported VirtIO devices. |
| 273 | `mkfs-v7.py --compressed` opts a fresh image into LZ4 data blocks with logical block checksums and a required feature bit. Allocation remains 4 KiB per logical block. |
| 274 | `UBACKUP retain` exports an indexed snapshot and `send-resume` reuses verified receiver chunks. Release the retention path with `unsnapshot`. |
| 275 | `backup-v7.py --recovery-key` seals offline images and publishes restored images after archive authentication and filesystem validation. |

See [OurFS v7](../ourfs-v7.md) and [backup and restore](../data-backup-restore.md)
for commands and format limits.

## Batch 56 · Kernel scalability and programming interfaces

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 276 | Extend per-CPU syscall execution for selected read-only descriptor and filesystem operations. | Run concurrent readers on four CPUs, verify descriptor ownership, namespace lifetime and page references, and compare throughput and lock contention with the boot-CPU broker path. |
| 277 | Implement explicit thread cancellation for descriptor waits and close-during-poll synchronization. | Cancel a blocked wait from another thread, close and reuse the descriptor, deliver the documented error, and verify no stale readiness event or leaked wait registration. |
| 278 | Add POSIX-style asynchronous signal delivery and alternate signal stacks for supported user runtimes. | Exercise masking, nested delivery, return, timer interruption and invalid handler addresses. Check protected-stack boundaries and cleanup after a process fault. |
| 279 | Add a file-backed page cache shared by executable loading and mapped file reads. | Map and execute the same immutable file in multiple processes, measure reduced repeated reads and resident pages, invalidate after replacement, and ensure old mappings retain their documented identity. |
| 280 | Implement a bounded kernel lock-dependency checker for debug builds. | Record lock classes and acquisition order, detect a synthetic cycle, and stress normal SMP, IRQ and filesystem paths without false lock-order violations or release-build overhead. |

### Tasks 276?280 implementation scope

The AArch64 reference runtime provides worker-local descriptor and RAMFS
metadata reads, generation-safe wait cancellation, masked and nested
asynchronous signals with alternate stacks, a shared boot-file read cache,
and debug lock-dependency tracking. See [VM and SMP](../core-vm-smp.md),
[File handles](../file-handles.md), and [Application environment](../application-environment.md)
for the supported operations and verification commands.

## Batch 57 · Desktop interaction and everyday applications

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 281 | Add desktop window occlusion, damage tracking and adaptive frame scheduling. | Render overlapping animated and static windows at supported resolutions, update only damaged regions, and compare frame times and pixel work. A stalled app does not block input or other windows. |
| 282 | Implement Unicode UTF-8 text rendering, font fallback and text editing boundaries. | Open a multilingual document, navigate and delete complete code points and combining sequences, and preserve bytes during save and reopen. Render missing glyphs visibly and reject malformed input safely. |
| 283 | Add safe clipboard exchange with explicit MIME types and per-session ownership. | Copy text and file references between authorized applications, enforce size bounds, and clear session access on logout or lock. Unsupported or malformed formats are rejected. |
| 284 | Add a native document and image viewer with asynchronous loading. | Open supported text, PNG and BMP documents from Files, zoom and scroll, cancel large loads, and tolerate truncated or malformed images without a desktop crash. |
| 285 | Implement a graphical software manager using the signed package catalog. | Search installed and available apps, display dependencies and provenance, preview updates, install or remove with authorized confirmation, and surface recovery options after a staged update fails. |

### Batch 57 implementation and verification

- 281. OurGUI queues damaged areas, skips regions obscured by higher windows, and adapts the frame rate to render cost. Host checks cover obscured damage and QEMU exercises overlapping windows, live resize, minimize, restore and keyboard routing.
- 282. The editor and bitmap UI share strict UTF-8 decoding and editing boundaries for supported combining marks. Host checks cover malformed UTF-8 and fallback glyphs. QEMU checked combining-sequence deletion, byte-exact save and reopen with CRLF, and rejection of malformed text. The fallback font has limited coverage.
- 283. The desktop clipboard carries UTF-8 and absolute file references with bounded payloads. It clears on lock and logout. The QEMU desktop suite checked the descriptor snapshot, typed path exchange and editor copy and paste.
- 284. Files and the OurGUI launcher open text, PNG and BMP in a cancellable viewer. QEMU rendered multilingual text and PNG/BMP samples, rejected a truncated PNG and closed the viewer while the compositor remained active.
- 285. Software searches catalog and installed packages, shows dependency and provenance details, and uses the existing signed package engine to apply confirmed changes. Focused QEMU runs installed a signed package and its dependencies through the GUI, verified the installed files, and removed the selected package after confirmation.

See [OurGUI usage](../hdmi-framebuffer.md) for controls. Hosted CI, comparative frame timings across resolutions, cancellation during a large decode, rollback after a failed GUI update, and physical Pi 5 desktop acceptance remain open for this batch.

## Batch 58 · SDK and application ecosystem

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 286 | Add a CMake-compatible cross-compilation toolchain and package configuration files. | Build a multi-library out-of-tree SDK sample on Windows and a second host, produce architecture-specific executables, and launch them from an extracted release. Record unsupported language/runtime features. |
| 287 | Extend POSIX compatibility for process spawning, directory streams, file metadata and portable time operations. | Run a common conformance program against the hosted reference and supported OurOS profiles. Report operation-level results and retain the existing syscall ABI compatibility. |
| 288 | Advance the native C toolchain toward reproducible multi-file self-hosting. | Compile an agreed subset of the native compiler or its available frontend from OurOS, compare behavior against the host-built version, and document remaining unsupported constructs. |
| 289 | Add a signed application repository client with resumable verified package acquisition. | Fetch catalog and payloads over authenticated TLS, reject stale or mismatched hashes and dependencies, resume a partial download, and install only the verified selected architecture. |
| 290 | Port a small upstream terminal or scripting utility with its regression corpus. | Pin the exact upstream source and license, run the supported host tests and corresponding OurOS tests on supported targets, and package the verified executable plus explicit capability requirements. |

### Batch 58 implementation and verification

- 286. The extracted SDK includes a CMake toolchain, package targets and a two-library sample. The Windows replay built and booted its AArch64, RV64 and x86_64 executables. Ubuntu under WSL independently built the AArch64 sample with Linux Arm GCC, and that executable ran in QEMU.
- 287. The AArch64 POSIX library supports default-action spawning, directory rewind, path-based metadata, monotonic and UTC clocks, and interruptible sleep. The same four operation groups passed on Ubuntu and AArch64 QEMU. RV64 and x86_64 continue to use the native runtime.
- 288. The production UCC integer lexer now spans two source files that UCC can compile. The host reference and both QEMU builds exercised the same decimal, hex, boundary and overflow checks. The two in-guest executables matched byte for byte. The rest of the compiler still requires its host toolchain.
- 289. `PKGGET acquire` binds selection to a supplied discovery digest and uses the signed index's architecture-specific catalog hash. The QEMU fixture rejected stale discovery, an altered catalog, the wrong version and a changed resume validator. It resumed an interrupted transfer and verified the resulting signed installation.
- 290. The pinned Yxml tokenizer is packaged with per-target signed catalogs, capability manifests and the upstream license. Six cases cover valid XML, CDATA, processing instructions, entities, malformed XML and truncation. The host driver and all three QEMU profiles matched the expected tokens, and each guest exercised pipeline input.

The Windows release workflow runs the new SDK and repository checks. Hosted CI for this revision remains open.

## Batch 59 · Network performance and interoperability

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 291 | Qualify Gigabit Ethernet operation and optimize RX/TX DMA batching on Pi 5. | Negotiate with a known Gigabit peer, measure TCP and UDP throughput and loss, and repeat with concurrent storage activity. Report actual negotiated rate and recover from carrier changes without stale DMA ownership. |
| 292 | Add DHCPv6 client support alongside SLAAC and explicit address-selection policy. | Test address and DNS acquisition, lease expiry, route preference, duplicate-address handling and coexistence with IPv4. Publish a reproducible dual-stack fixture and address/route state. |
| 293 | Extend the HTTPS client with HTTP/2 framing and bounded stream multiplexing. | Negotiate the supported ALPN protocol against a reference server, transfer multiple concurrent streams, enforce flow-control and header limits, and reject invalid frames and stream transitions. |
| 294 | Add an authenticated file-sharing client and server using the existing SSH transport. | Exercise directory listing, upload/download, rename and cancellation with stock clients. Enforce per-account root boundaries, file permissions and size limits, and retain prior bytes on interrupted writes. |
| 295 | Qualify automatic wired/Wi-Fi failover with application reconnect and persistent profile recovery. | Use a peer reachable through both interfaces. Transfer during cable loss, reconnect and DHCP renewal, verify the new route and application-level restart/resume, and compare hashes without assuming TCP sessions migrate transparently. |

### Batch 59 implementation and verification

- 291. GEM returns both available RX descriptors in a batch and reports batch counters alongside negotiated speed, TX completion and RX overrun counts. Native RP1 tests passed. TX remains limited to one DMA-owned frame at a time. Physical Gigabit throughput and concurrent storage measurements are pending.
- 292. DHCPv6 lease state and DAD integration are shared by VirtIO and RP1 Ethernet. Source preference can be selected between SLAAC and DHCPv6. QEMU verified DNS advertisement, assignment, renewal, expiry, duplicate rejection, SLAAC fallback and continued IPv4 routing. Physical wired DHCPv6 and application IPv6 DNS resolver qualification remain open.
- 293. The authenticated HTTPS client supports ALPN h2, two concurrent GET streams, bounded HPACK decoding and per-frame receive credit. Node's reference server delivered 160 KiB across two streams on one TLS connection and exercised reset rejection.
- 294. SFTP v3 adds home-confined authenticated sessions, directory listing, rename, and bounded native get/put operations. The QEMU interoperability suite passed OpenSSH scp/sftp transfers, listing, rename, incomplete-upload retention, path confinement and native client byte parity.
- 295. Dual-uplink profile persistence and fallback to the previous profile passed in QEMU. Existing QEMU route-switch and authenticated range-resume tests passed. A physical Pi 5 transfer across cable loss and return is pending.

Hosted CI and physical qualification remain open for this revision.

## Batch 60 · Security and system administration

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 296 | Add per-application filesystem and network sandbox profiles derived from signed manifests. | Launch two applications with different resource permissions. Allowed operations complete, forbidden paths, interfaces and network destinations return specific denials, and attempts through inherited descriptors remain constrained. |
| 297 | Add password change, account disable and session revocation with audit records. | Change a test account password, reject the old credential, disable login and revoke active sessions while preserving administrator recovery. Interrupted account updates leave a recoverable state. |
| 298 | Add replay-resistant signed update metadata with expiry and monotonic version tracking. | Accept a valid update and documented key transition, reject stale, expired, replayed and wrong-target metadata, and exercise recovery after an interrupted metadata publication. |
| 299 | Implement secure entropy health and key-store lifecycle diagnostics. | Exercise seeded and failed entropy sources, verify bounded refusal when entropy is unavailable, and test key creation, use, explicit removal and crash cleanup without exposing secrets in support logs. |
| 300 | Extend user-space security regression and parser fuzzing to package, filesystem and network interfaces. | Run seeded mutation corpora and sanitizer builds, retain crashing inputs for deterministic replay, and demonstrate that malformed data cannot escape the intended privilege boundary, leak handles or corrupt unrelated state. |

### Batch 60 implementation and verification

- 296. Signed `sandbox.bin` package members configure private service roots, PID and IPC namespaces, intersected capability masks, and an optional fixed IPv4 TCP destination/port/interface. The QEMU fixture runs two independently signed policies with denied file access, network destinations, wrong-interface access, process creation and absent inherited descriptors. UDP, IPv6 and listeners are denied for this initial profile.
- 297. Monitor password changes, account disable/enable and revocation reuse the persistent account database. The QEMU fixture checks old/new credentials, active service revocation, disabled login, recovery after an injected password-write failure, and the durable audit chain.
- 298. Signed target-specific freshness records bind catalog bytes to a sequence and UTC validity bounds. The protected high-water mark is persisted before publication. A QEMU cut at that boundary rejects the stale cached catalog and allows the same authenticated update to complete on reboot. Key rotation uses the existing dual-signed transition. Explicit administrator offline imports remain supported.
- 299. Entropy and key-store counters expose lifecycle totals without key material. Native RNG200 tests exercised seeded samples, timeouts, repetition and 584 injected I/O failures. QEMU tests exercise key generation, use, revocation, fault cleanup, and refused generation with absent or repeating entropy.
- 300. A seeded corpus exercises 4,800 package metadata, tar archive and DNS mutations under GCC and Clang address/undefined-behavior sanitizers. The harness retains the failing input for replay and CI uploads it with sanitizer diagnostics. QEMU tests cover privilege checks and data integrity after interrupted security updates.

See [security administration](../security-administration.md) for commands, policy limits and replay instructions. Hosted CI qualification remains open.

## Batch 61 · Cross-architecture and virtualization

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 301 | Qualify RV64 secondary runtime features against the AArch64 process and filesystem ABI. | Exercise selected shared mappings, synchronization, process budgets and descriptor lifetime tests on packaged RV64 releases. Missing capabilities are explicit, and supported operations match documented results. |
| 302 | Implement x86_64 shared-library loading for the supported ELF64 runtime profile. | Load PIE applications and a versioned dependent library graph, verify relocation and permission checks, refuse malformed dependencies and release all mappings after exit. |
| 303 | Extend the x86_64 UEFI profile with storage and keyboard configuration for a bootable desktop candidate. | Start from the packaged boot image, mount the intended data volume, present a usable serial or graphical session, and verify input, clean shutdown and recovery in QEMU. |
| 304 | Add managed OurHV guest resource accounting and admission control across persistent inventories. | Start multiple guests with explicit memory, CPU and device limits, reject excess admission, reconcile host charges after stop and restart, and retain overlay integrity. |
| 305 | Implement a versioned OurHV guest export/import format for portable stopped-guest migration. | Export a stopped guest and verified overlay, import on a compatible host, compare guest data and configuration, and reject incompatible CPU profiles or corrupted bundles before publishing an inventory entry. |

### Batch 61 implementation

- 301. RV64 anonymous shared mappings retain their physical backing on fork; private pages retain COW. Added mapping and process-local PI checks, pipeline budget coverage, and packaged release execution.
- 302. x86_64 ELF64 PIE and bounded dependent libraries use checked RELA relocations, private data and segment permissions. Added version-one transitive library fixtures and invalid dependency/relocation cases.
- 303. x86_64 UEFI shell accepts PC keyboard input alongside UART; QEMU verifies persisted data across OVMF shutdown and restart.
- 304. OurHV persists admission limits, preflights aggregate resource charges, holds an inventory session lease and reports released charges.
- 305. OurHV stopped-guest migration uses a versioned manifest, verified overlay and readiness digest; import validates boot assets and hardware profile before publishing.

Local verification on 2026-12-20 passed both extracted release acceptance runs (`riscv64` and `x86_64`), including backup/restore, prior-release upgrade/rollback and offline filesystem checks. RV64's packaged runtime also passed the new shared mapping, pipeline and mixed descriptor probes. x86_64 passed the OVMF keyboard and persistence probes and 20 four-CPU SMP boots. The OurHV inventory suite passed aggregate admission refusal, charge reconciliation, stopped overlay migration, empty-overlay migration, corrupt and incompatible bundle rejection, and restart. Native ELF parser mutation tests, the frozen ABI check and evidence regression checks passed.

Local release reports are under `build/phase301-305-release-final/`; inventory UART logs are under `build/phase305-inventory-final3/`. Both release manifests record the same tested source-input SHA-256 (`a0bc49650961a298ed737014e9a8c022f32ff52505338cdb44e9fde129f677ee`) with a modified working tree based on `a3878f0`.

See [runtime and inventory operations](../architecture-parity-and-guest-inventory.md), [RV64](../riscv64.md) and [x86_64](../x86_64.md) for the supported profiles. Hosted CI, physical hardware qualification and migration between independent physical hosts remain open.

## Batch 62 · Installation, physical release and daily-use qualification

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 306 | Build a guided installer for a dedicated Pi 5 USB, SD or supported NVMe target. | Identify the selected target by stable identity, preview layout and data impact, verify the signed image and exact readback, and boot an installation with its expected partition and filesystem hashes. Test ambiguous-target refusal on disposable media. |
| 307 | Qualify a real kernel-version upgrade with populated Pi 5 data and applications. | Boot a verified older installation, stage a newer signed image, compare migrated accounts, network settings and file hashes, commit, then exercise an independent failed trial and recovery. Record both kernel versions and image digests. |
| 308 | Add a maintainable system recovery and factory-reset workflow. | From UART and HDMI, export a verified backup, diagnose a failed boot, and restore or reset only an explicitly selected installation. Confirm previously backed-up files can be recovered and other media remain intact. |
| 309 | Run an extended physical daily-use acceptance and independent release replay. | Exercise the available Pi hardware, desktop, input, networking, applications, update and backup over a documented multi-hour workload. A second operator verifies usability and an independent machine validates package provenance and reproducibility. |
| 310 | Publish the next OurOS release candidate, compatibility matrix and support handoff. | Generate installation, recovery, release notes, migration floor, SDK version, artifact hashes and capability evidence for all targets. Promote only when required CI, reproducibility, hardware and independent acceptance gates pass for that revision. |

### Batch 62 implementation

- 306. Signed guided installer validates the detached manifest with a trusted public key, verifies the A/B layout and OurFS volume, selects a stable disk identity, previews the impact, and verifies exact readback. The disposable-file test rejects duplicate selection, incorrect confirmation and invalid signatures, checks unrelated media, and boots the written image in QEMU.
- 307. Two-version upgrade tooling prepares signed upgrade and failed-trial bundles for distinct kernel and source revisions. The evidence verifier checks the five ordered boots, authenticated account, network profile, persistent file hashes, application execution, commit and watchdog recovery. Physical execution is pending hardware.
- 308. Factory reset verifies a full backup round-trip and creates a separate authenticated factory image. QEMU confirms the previous data is recoverable and the factory reset removes the fixture. Physical UART and HDMI recovery acceptance remains pending.
- 309. Daily-use checklist and evidence review now require an independent operator, a minimum two-hour session and at least three distinct soak captures. Independent-host replay and physical daily use remain pending.
- 310. Candidate handoff verifies all four release archives and SDK provenance and records matching acceptance results, hashes, migration floors and release notes. Preview promotion requires matching installation and real-version upgrade reports in addition to the existing gates.

Local verification on 2026-12-20 passed all four packaged release acceptance runs (AArch64, RV64, x86_64 and Pi 5), including the guided installation/reset rehearsal in the Pi target, offline `fsck`, backup restore and signed A/B recovery. The consolidated candidate set and SDK provenance verified with source-input SHA-256 `2ee707b8e668214622ac2e4a7c0d32b8dea377212251e48855f89afc57b20a0c` (modified working tree based on `57f7550`). The distinct-version trial bundles were generated with a disposable qualification signing key, from previous kernel SHA-256 `0ff0e38ed0d8045e0e18d81c0c5ed17d9ff1c1b4d83ed77f04ded2b3e2cf9689` to candidate kernel SHA-256 `33513562003c07dc8c20ebca63e2cc2771b5e1f6ff3c7181ccf378acc89ff0e7`. The Pi archive replay also passed on the producing host; the promotion gate correctly rejected same-host replay and missing physical/hosted/independent evidence.

Artifacts and acceptance reports are under `build/phase306-310-candidate/`, the consolidated handoff under `build/phase306-310-handoff/`, and the local replay and blocked promotion reports under `build/phase306-310-local-replay.json` and `build/phase306-310-promotion/`. The local trial fixture and daily-use kit are under `build/phase307-version-trial-fixture/` and `build/phase309-daily-kit/`.

See [Pi 5 guided installation and acceptance](../pi5-installation-and-acceptance.md) for commands and evidence requirements. Hardware was unavailable for this implementation batch. A clean committed build, hosted CI, reproducibility, physical acceptance and independent-host/operator qualification remain required before promotion.

## Delivery order and verification

1. Complete 261–265 first. The CI baseline and local replay workflow should precede subsequent feature batches.
2. Implement 266–270 using emulator and mock-controller checks where available. Finish physical acceptance when the HDMI monitor, USB3/UAS media, spare microSD, NVMe and audio equipment are available.
3. Complete 271–275 before installation and recovery work. Preserve existing on-disk compatibility and use explicit feature flags for new formats.
4. Land 276–280 before broadening runtime-intensive desktop and SDK features. Use the existing AArch64 reference implementation and maintain target capability declarations.
5. Deliver 281–300 in five-task batches with SDK and network dependencies resolved before application deployment. Security changes require adversarial and failure-recovery tests.
6. Complete 301–305 using each architecture's supported execution profile. Finish 306–310 on the verified release candidate.

Each batch records the implementation revision, build commands, test results,
artifact identities, and actual hardware coverage. Run affected host and QEMU
checks locally, then require a successful hosted workflow for the exact commit.
Record performance against a matching profile and keep the established
reference ceilings visible. Hardware-dependent tasks remain awaiting physical
acceptance until measured evidence exists. Carry forward the outstanding
qualification requirements in the [preview handoff](../preview-handoff.md).
