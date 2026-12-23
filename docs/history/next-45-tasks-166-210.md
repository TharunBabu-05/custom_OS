# OurOS roadmap · tasks 166–210

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

These 45 tasks move OurOS toward a release that can be installed, upgraded,
and used for development on multiple architectures. Every task has a testable
acceptance criterion. Host and QEMU work can start immediately. Physical
results attach to the exact image tested.

This plan follows [tasks 126–165](next-40-tasks-126-165.md) and builds on the
[SDK contract](../../user/sdk/README.md), [OurFS v7](../ourfs-v7.md), and
[release qualification workflow](../../.github/workflows/verify.yml).

## Batch 34 · CI diagnosis and artifact identity

| ID | Task | Acceptance |
| --- | --- | --- |
| 166 | Publish one failure bundle per QEMU case. | A forced guest exit, timeout, and QEMU startup failure each preserve UART, QEMU stderr, command, fixture hash, and last completed assertion. The job summary links to the affected case. |
| 167 | Validate fixture component versions across jobs. | Swapping in an older application or kernel inside a correctly hashed bundle fails before boot and identifies the mismatched payload. A matching fixture passes all consuming jobs. |
| 168 | Test runner timing variation explicitly. | Repeat the v7 streaming and TCP firewall cases under both idle and contended runners. Record every result and elapsed time. An intentional failure remains a failure even if a repeat passes. |
| 169 | Record the environment behind performance claims. | Include accelerator, host CPU availability, guest configuration and workload revision. A known slowdown trips the budget on a matching profile. An incompatible profile cannot supply a baseline. |
| 170 | Test the consolidated qualification verdict. | Missing, duplicated and wrong-revision artifacts each produce an unqualified report. A fresh hosted run with matching artifacts and passing required jobs produces a qualified verdict. |

Batch 34 uses the common QEMU Python sessions for live case evidence. Windows
verification uploads UART, stderr and result JSON for those sessions. The
job summary identifies failures inside the log artifact. The fixture producer
seals the revision, workflow run, disk, kernels and app inventory separately
from the tar checksum. The Windows consumers validate both before boot.

Use the stream-timing and tcp-timing profiles in scripts/test-ci-repeat.py to
repeat the two regressions under idle conditions and deterministic CPU load.
Both profiles must pass. The report keeps every elapsed time, seed and outcome.
Release and mixed-load benchmarks record QEMU and guest settings, host CPU
availability, and workload source hashes. Comparisons require matching
profiles. The consolidated qualification gate still needs a passing hosted
run on the resulting commit.

## Batch 35 · Durable storage and upgrades

| ID | Task | Acceptance |
| --- | --- | --- |
| 171 | Add crash injection at named OurFS journal transitions. | Cut before publication, after commit and during home-sector replay. Boot twice and compare bytes, ownership and allocation with the permitted outcomes. |
| 172 | Check disk-format compatibility before staging an OS upgrade. | Reject an incompatible filesystem feature set before changing the boot selector. The known-good slot still mounts and reads the original data. |
| 173 | Add incremental backup from a retained snapshot. | Restore a full export plus two deltas containing renames, deletions and sparse growth. The restored tree matches an independent manifest. Missing chunks stop restore before publication. |
| 174 | Add resumable scrubbing with an I/O budget. | Resume after reboot without rescanning completed ranges. Report a damaged block and its owning paths while a foreground writer stays within its recorded latency budget. |
| 175 | Qualify flush and removal semantics by storage transport. | Exercise clean shutdown, simulated power loss and surprise removal on the supported emulated USB BOT, VirtIO and NVMe paths. Report durable bytes, errors and remount behavior per transport. |

The named journal regression targets the flush before publication, the flush
after publication, and the first replayed home sector. It checks two fresh
volume opens against the expected old or new bytes, owner, mode and allocation.
The marked NVMe cut fixture exercises the same transitions across separate
guest boots. Each recovery checks the allocation metadata and the expected
presence or absence of the file.

A release may include a signed 16-byte `DATAFMT.BIN` entry. It contains
`OUROSDF1`, the little-endian 32-bit format version (currently 7), and a
32-bit mask of the features the release can read. Staging checks the partition,
encryption marker, superblock, declared features and clean journal before any
slot writes. Earlier bundles can omit this entry.

Use `scripts/backup-v7-incremental.py` to export a retained snapshot on an
offline image. Supply prior archives in order when saving a delta. The
snapshot manifest is a complete ordered namespace; a delta supplies only
new content-addressed records. Restore verifies the entire chain, rebuilds
on a scratch image, and checks its logical export before publishing the image.

`scripts/scrub-v7.py` checkpoints a sector-budgeted scan on the host. Reuse
the checkpoint with the same offline image. Changed images require a fresh
scan. The tool reports the physical block on level or payload checksum
failures and can list readable owning paths with `--owners`. The running
kernel's `datascrub` also reports the physical block on these failures.

`scripts/test-storage-durability.py` records per-transport UART evidence and
a JSON matrix. USB BOT passed flush, forced QEMU termination and hot-unplug
with an I/O error and successful remount. VirtIO-MMIO passed flush and
termination. Its QEMU bus rejected hot-unplug. NVMe replayed a committed
journal and kept the same SHA-256 after an orderly reboot. NVMe removal and
physical power loss remain open. The scrub regression covers the offline
sector budget and resume. On a local QEMU run, a live writer finished in
1.27 seconds across five scrub slices, compared with 1.20 seconds without
scrubbing. Both runs stayed within the 12-second fixture budget.

## Batch 36 · SDK and application parity

| ID | Task | Acceptance |
| --- | --- | --- |
| 176 | Bind the SDK capability report to the exact SDK and boot images. | Replay one source on AArch64, RV64 and x86_64. Reject stale reports by hash and name the target when a supported capability unexpectedly returns unsupported. |
| 177 | Align mixed-descriptor readiness behavior across the ports. | One SDK test checks EOF, hangup, duplicate descriptors, cancellation and close during a wait. Publish verified descriptor types and remaining differences per architecture. |
| 178 | Support multiple shared-library dependencies on RV64. | Load an app with two dependent libraries from a signed package. Missing dependencies, dependency cycles and unsupported relocations fail cleanly. Mapping counts return to baseline. |
| 179 | Add a relocatable SDK project bootstrap command. | Install the SDK in a clean directory containing spaces. Generate a multi-file project, build it for all three targets and run its smoke test from their packaged images. |
| 180 | Port an upstream XML parser workload to all three targets. | Pin the upstream release, run its supported native tests and parse the same streamed input on each architecture. Check canonical output bytes and malformed-input results independently on the host. |

The SDK contract records the SDK ZIP, boot disk, boot partition and kernel
SHA-256 per target. The same contract builds an SDK-generated two-source
project from directories containing spaces and runs the pinned Yxml upstream
token driver against valid, malformed and truncated inputs. The portability
fixture exercises pipeline and TCP readiness, including duplicate poll rows,
peer shutdown, EOF, a closed descriptor, and cancellation by the process
budget. Explicit user cancellation and same-descriptor close from another
thread remain outside that tested profile.

RV64 loads libraries from the boot library directory. The signed SDK package
installs the executable under `/data`; library provisioning remains a boot
image operation. The compatibility suite exercises missing libraries, a
dependency cycle and an unsupported relocation.

## Batch 37 · Packages and supervised services

| ID | Task | Acceptance |
| --- | --- | --- |
| 181 | Resolve signed package dependency versions before install. | Resolve a diamond dependency graph deterministically. Conflicting versions, cycles and missing architecture variants fail before changing installed files. |
| 182 | Make a dependency-set update atomic. | Interrupt staging and activation of a multi-package release. Reboot with the complete old or new set, preserve configuration and report every active package version. |
| 183 | Support offline package bundles for rescue installs. | Import a signed catalog and its payloads from a local archive without network access. Refuse an incomplete bundle and allow the verified bundle to install from the rescue environment. |
| 184 | Add service dependency ordering and restart budgets. | Boot a service tree in dependency order, restart one failed child and stop restarting after the configured limit. An unrelated service stays reachable throughout. |
| 185 | Make installed OS and app provenance inspectable. | Report source revision, hashes, signer IDs and active package versions from the installed system and rescue shell. Detect a mismatched payload on explicit verification. |

Tasks 181?185 are implemented. The AArch64 QEMU lifecycle suite verifies
the signed diamond, invalid graph rejection, all three update cut points,
configuration retention, offline import and rescue install, service ordering
and the restart limit, and refusal of a mismatched installed kernel. The
Windows boot-platform job runs the same suite. Physical Pi 5 acceptance
remains pending.

[Commands and format notes](../storage-apps.md#signed-packages) ?
[Lifecycle suite](../../scripts/test-package-lifecycle.py)

## Batch 38 · Network resilience and diagnosis

| ID | Task | Acceptance |
| --- | --- | --- |
| 186 | Bind supervised listeners by address and interface. | Test separate IPv4 and IPv6 bindings on two fixture interfaces. A local client connects through the selected interface, and a probe on the other interface gets the documented refusal. |
| 187 | Scope DNS cache entries to a network context. | Two fixture resolvers give different answers for the same name. Switching context picks the new resolver. Verify TTL and NXDOMAIN expiration independently. |
| 188 | Bound application recovery after route changes. | Emulate a link loss during requests. Pending operations finish or return the documented error within their deadline. New requests use the surviving route and resource counts return to baseline. |
| 189 | Qualify service fairness under sustained load. | Exercise concurrent HTTP and SSH clients with slow readers and stalled handshakes. Publish per-client completion, p95 latency and resource high-water marks while an independent listener stays responsive. |
| 190 | Correlate socket, route and policy events in one report. | A controlled local capture contains a refusal, retransmission and successful connection. Match each application outcome to its interface, policy decision and packet sequence. |

Tasks 186?190 passed the Windows AArch64 QEMU fixtures. They exercise a
secondary IPv4 listener and a primary IPv6 listener, resolver isolation and
independent positive and NXDOMAIN expiry, bounded link-loss recovery, and
concurrent HTTP/SSH with an independent HTTP client. The packet report
matches a wrong-interface reset and joins firewall, retry, and successful
connection events to a port tuple and TCP sequence. Pi 5 hardware
verification is pending.

[Listener and diagnostic commands](../tcp-sockets.md#supervised-listeners-and-route-changes) ?
[Two-interface test](../../scripts/test-qemu-uplink.py) ?
[Service workload](../../scripts/test-network-services.py)

## Batch 39 · Managed OurHV guests

| ID | Task | Acceptance |
| --- | --- | --- |
| 191 | Add named VM profiles with versioned virtual hardware. | Start a VM from a validated CPU, RAM, disk and network profile. Reject an incompatible profile before starting a vCPU and verify existing supported checkpoint versions remain readable. |
| 192 | Add aggregate execution budgets for groups of VMs. | Run a CPU-heavy guest alongside an interactive sibling. Measure their configured scheduling shares and verify aggregate device charges return to baseline on teardown. |
| 193 | Grow guest overlays beyond the 256-sector limit. | Use indexed sparse allocation with bounded host memory. Reopen after interrupted publication, verify the shared base digest and reclaim space after discarding an overlay. |
| 194 | Export a checkpoint with its required disk state. | Restore a paused VM on a second QEMU host with compatible virtual hardware. A missing or replaced backing payload fails preflight before guest execution. |
| 195 | Run a managed nested guest from boot through service recovery. | Boot a nested kernel from an immutable base, reach an EL0 service over the virtual network, checkpoint and restore, then verify persisted data and host resource cleanup. |

The managed OurHV commands and checkpoint formats are described in the
[OurHV runtime guide](../isolation-runtime.md#managed-profiles-and-portable-checkpoints).
The [managed QEMU suite](../../scripts/test-ourhv-qemu.py) exercises weighted
execution, overlay recovery and reclamation, portable restore, and nested
guest network and storage recovery.

## Batch 40 · A daily-use desktop

| ID | Task | Acceptance |
| --- | --- | --- |
| 196 | Add a desktop launcher and interactive workspace enrollment. | Launch installed apps by keyboard and pointer, save a live workspace and restore order and focus. A missing app produces a dismissible notice and the remaining apps open. |
| 197 | Add transactional file operations to the graphical file manager. | Copy, move and rename with progress, cancellation and destination-conflict choices. Inject a write failure and verify the existing destination and original source hashes. |
| 198 | Recover editor checkpoints after moves and conflicting edits. | Rename a source, edit it independently and recover the checkpoint into a separate file. Inject a cut during publication of a large checkpoint and verify the preceding durable state. |
| 199 | Enable keyboard-only desktop navigation. | Traverse the launcher, applications and dialogs with visible focus at all three emulated resolutions. Closing a modal returns focus to the control that opened it. |
| 200 | Measure and bound compositor frame latency. | Record p95 input-to-frame latency and damaged pixels on a fixed QEMU profile. Small changes repaint a bounded region. Resize during updates keeps live window contents valid. |

## Batch 41 · Kernel behavior under sustained load

| ID | Task | Acceptance |
| --- | --- | --- |
| 201 | Verify lock ordering for shared VFS and socket paths. | Add lock-order assertions where practical and run a mixed four-core workload. A test-only inverted order produces a diagnostic identifying both locks. |
| 202 | Account shared pages consistently in resource groups. | Measure unique physical backing and per-process mappings under mmap, fork and pinning. Limits charge the documented owner. Reclaim in one group leaves independent work responsive. |
| 203 | Bound foreground stalls under writeback and memory pressure. | Run shell commands and socket traffic alongside continuous writes and reclaim. Compare p95 and p99 to a matching baseline and record the cause of stalls over budget. |
| 204 | Balance storage and network completions across workers. | Measure per-core work under simultaneous disk and network load. Park a worker at a safe point. Outstanding requests complete exactly once on eligible CPUs. |
| 205 | Gate a long-running kernel resource soak. | Cycle connections, subprocess failures, mappings and service restarts. Reconcile page, descriptor, VM and device claims and retain the traces for any unexpected growth. |

## Batch 42 · Physical acceptance and release handoff

| ID | Task | Acceptance |
| --- | --- | --- |
| 206 | Bind Pi 5 acceptance evidence to image and hardware identity. | Record ZIP, image and kernel hashes, board revision, boot transport and attached peripherals. The verifier rejects a transcript from a different image. |
| 207 | Finish signed Pi 5 A/B acceptance on the current candidate. | Capture a cold USB boot, signed trial commit and watchdog fallback. Record firmware-selected partition and mounted slot separately, and verify the same data sentinel at each stage. |
| 208 | Qualify one additional physical storage transport. | With suitable microSD or NVMe media, record a durable write, controlled power cut, reboot readback and clean remount. Report the tested device and transport. |
| 209 | Qualify the integrated Pi 5 HDMI and USB console. | Capture the physical display mode, desktop launch, keyboard and mouse input, window resize and input reconnect while the boot storage stays available. |
| 210 | Replay the release candidate independently. | A second clean environment verifies the archives, follows installation and restores a verified backup. Publish supported targets, outstanding checks and the qualification verdict. |

## Delivery order

Start with **166–170** so later batches produce evidence that can be replayed.
Use **171–175** to establish storage guarantees before atomic package updates
in 182 and larger overlays in 193. Use **176–180** as the application contract
for packaging and desktop projects. Run 189, 195 and 205 before handing off
the final candidate.

Start task 206 offline now. Tasks 207–209 can run in parallel when the Pi 5,
display or additional storage is available. Keep hardware results distinct
from host and QEMU results.

For each batch, record the build revision, exact commands, target and evidence.
Run the affected host and QEMU suites, ABI checks and documentation checks.
When OS inputs change, verify the flashable ZIP and manifest and clean up the
disposable raw build image. Provide a commit message and leave the GitHub
push to the repository owner.
