# OurOS roadmap for tasks 211–260

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

**Status** · Proposed, December 18, 2026  
**Goal** · Make OurOS a Pi 5 system someone can install, use, update, and recover from HDMI and USB. Keep AArch64, RV64, and x86_64 QEMU releases useful for development and publish the limits of each target.

This plan follows [tasks 166–210](next-45-tasks-166-210.md). The current Pi 5 candidate passed archive verification, exact backup restore, and signed installation and fallback in QEMU. Its physical A/B, spare-media and HDMI checks (207–209) and separate-machine replay (210) are still open. Use the [Pi 5 handoff](../pi5-release-handoff.md) when the hardware or second machine becomes available.

## Batch 43 · Release qualification and recovery

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 211 | Add a promotion command that combines CI, physical evidence and independent replay. | A candidate with matching evidence passes. Missing, stale, duplicate or wrong-image evidence blocks promotion with a reason for each failed gate. |
| 212 | Ship a hardware acceptance capture kit from the release manifest. | A clean Windows workspace generates the candidate-specific commands, paths and expected digests. Preparing the kit performs no writes to attached drives. |
| 213 | Add read-only recovery diagnostics to the HDMI and serial menus. | On a simulated failed trial boot, select the diagnostics using only a keyboard. Export the boot slot, last failure and volume status without modifying installed data. |
| 214 | Preflight recovery targets by device identity, capacity and contents. | Present two same-size drives and a truncated image. Reject an ambiguous or undersized target before any write. An explicitly selected fixture passes readback validation. |
| 215 | Generate the release handoff and capability matrix from qualification evidence. | Each target lists verified capabilities, pending checks, artifact hashes and its supported installation path. Changing one evidence record changes the corresponding verdict. |

## Batch 44 · OurFS growth and recovery

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 216 | Add offline OurFS v7 volume growth into adjacent free space. | Grow a copy of an older volume, verify all original hashes, and write into the new range. Reject overlapping partitions and preserve a recoverable volume across an interrupted update. |
| 217 | Identify corrupted files during a read-only scrub. | Inject one metadata error and one data error. The scrub reports the affected object or path, exits with a distinct status, and leaves the input image hash intact. |
| 218 | Restore selected files and directories from a verified backup. | Recover a subtree into a new location, preserving modes and contents. A damaged backup or interrupted copy leaves existing destination files intact. |
| 219 | Support incremental directory enumeration for large file trees. | Scan a 10,000-entry fixture in bounded pages. A concurrent rename produces the documented restart behavior without silently omitting entries. Record memory and latency. |
| 220 | Qualify write ordering across USB, microSD and NVMe. | Run common sync, cut and recovery cases against emulated transports. Publish physical results per tested device. A transport without a verified flush path reports its durability limits. |

## Batch 45 · Pi 5 boot and device usability

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 221 | Add a persistent boot selector for desktop, shell and rescue. | On Pi 5, choose each path from HDMI and recover a default when settings are invalid. Boot remains reachable through UART. |
| 222 | Add a unified storage and USB device inventory. | Display controller path, stable device identity, capacity and mount ownership. Reconnecting identical devices updates the inventory without changing unrelated mounts. |
| 223 | Handle HID modifiers, wheel input and hotplug across USB hubs. | Run simultaneous typing, scrolling and storage reads through a powered hub. Reconnect keyboard and mouse with keys held and verify no stale modifiers or lost storage mounts. |
| 224 | Make HDMI display settings persist with a timed rollback. | Offer supported display modes and retain an accepted choice across reboot. An unusable mode rolls back after the timeout and a recovered desktop remains interactive. |
| 225 | Add safe removal and reinsertion for a secondary removable volume. | A busy device returns an actionable reason. After flushing and removal, no stale handles survive. Reinsert the same media, remount it, and verify data and boot-device continuity. |

## Batch 46 · Network usability and interoperability

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 226 | Add persistent network profiles and a secret-entry flow. | Save wired and wireless settings, reboot, and reconnect. Profiles contain no plaintext credentials in exports or logs, and malformed profiles restore the previous usable state. |
| 227 | Make IPv6 routing and lease changes observable. | Exercise two router advertisements, DNS changes and address expiry in a controlled fixture. Inspect selected addresses and routes as they are renewed or withdrawn. |
| 228 | Add cancellation and bounded resume to the HTTPS download app. | Drop and restore the link during a download. Resume only when the validator matches, discard incompatible partial state, and verify the final hash before publication. |
| 229 | Add a local network diagnostics panel. | Show interface state, selected routes, resolver and last failure from kernel counters. An offline fixture and a working interface produce different, actionable results. |
| 230 | Expand standard SSH client interoperability for file transfer. | Transfer a fixture between OurOS and stock OpenSSH using a documented file-transfer subset. Reject unsupported requests and preserve existing files after an interrupted transfer. |

## Batch 47 · Desktop sessions and applications

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 231 | Derive launcher entries from installed app metadata. | Install and remove a signed app and confirm the launcher and file-open actions update. Invalid metadata is skipped without interfering with other entries. |
| 232 | Add searchable file browsing with cancellation. | Filter a large directory from the keyboard. Cancel a running search, retain the selected file, and show results without stalling independent windows. |
| 233 | Add a task monitor and graphical service controls. | Inspect per-process CPU, memory and exit status, stop a selected fixture, and restart a failed service. An ordinary account receives a clear denial for unauthorized actions. |
| 234 | Add a session lock with a dependable unlock path. | Lock from keyboard and pointer, switch away and back, and unlock with the enrolled account. Ordinary window input and clipboard access remain blocked while locked. |
| 235 | Add desktop scaling and keyboard shortcuts for common actions. | Restore readable layouts and visible focus with both normal and enlarged text. Navigate launch, file dialogs and session controls without a pointer at the supported resolutions. |

## Batch 48 · SDK, packaging and application ecosystem

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 236 | Publish a versioned SDK capability query and app compatibility manifest. | An app built for one profile can discover supported ABI features. Missing requirements yield a specific diagnostic before installation or launch. |
| 237 | Add a package upgrade preview with configuration diffs. | Preview dependencies, space use and configuration changes without touching disk state. An actual upgrade reports the same plan or a clear reason for recalculating it. |
| 238 | Add automatic retention and cleanup for inactive package versions. | Keep versions needed for rollback or live processes. Collect unused payloads and report bytes reclaimed while an earlier valid rollback remains possible. |
| 239 | Port an upstream directory-tree utility through the POSIX SDK. | Build a pinned release of an upstream tool such as `tree` from the extracted SDK. Compare depth-limited and filtered listings against the upstream host build. Publish a signed package for each demonstrated architecture. |
| 240 | Qualify a graphical third-party app built outside the tree. | Use only the extracted SDK and documented APIs to build, package and install an app. Its window, file selection and clean exit pass in the reference desktop. |

## Batch 49 · Kernel behavior and diagnostics

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 241 | Add a bounded writeback queue with fairness across resource groups. | A bulk writer, a small synchronous writer and a shell run concurrently. Publish queue depth and per-group latency. A failed write releases its reservation for retry. |
| 242 | Add per-group reclaim and pressure events to the diagnostic ABI. | Distinguish local reclaim, global fallback and quota refusal. Compare counters and event order with a controlled four-core workload and reconcile usage after cleanup. |
| 243 | Record a persistent crash summary with bounded storage. | Trigger an authorized test fault and reboot. Recovery reports the affected component and last trace markers. A full or unusable diagnostic volume leaves boot available. |
| 244 | Add device restart diagnostics for recoverable driver failures. | Inject a transient VirtIO block or network failure. The driver reports completion, cancellation or retry for each request and state returns to baseline after restart. |
| 245 | Extend soak coverage to a configurable overnight run. | Run mixed device I/O, service lifecycle and pressure for eight hours on the reference profile. Report duration, worst stalls and high-water marks, and retain a resource diff and trace on failure. |

## Batch 50 · Accounts and system administration

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 246 | Add per-user home directories and default file permissions. | Two accounts create private files, deliberately share one file, and retain the expected access rules after reboot and backup restore. |
| 247 | Add an explicit service privilege matrix. | Give services separate identities and narrow permissions. A permitted service can bind and read its intended files, while unauthorized writes and management actions are denied and logged. |
| 248 | Add an auditable trust-key rotation workflow. | Stage a new release signer, accept the intended transition and retire the old signer. Test interrupted rotation and verify recovery can still accept the authorized release. |
| 249 | Schedule local maintenance with bounded runtime and cleanup. | Run scrub, backup and log rotation from a simple schedule. A slow or failing job exits within its budget and does not block user sessions. |
| 250 | Add a privacy-conscious support bundle export. | Export versioned device, service and trace summaries. Fixture passwords, private keys and sensitive environment values are omitted, and the bundle can be read from another machine. |

[Local operations guide](../local-operations.md)

## Batch 51 · Architecture parity and VM management

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 251 | Add one portable process and descriptor conformance suite. | Run the same SDK fixture on AArch64, RV64 and x86_64. Report every tested operation and fail on an unexpected missing capability. |
| 252 | Close selected RV64 file-descriptor readiness gaps. | Verify simultaneous pipe, file and socket waits, plus cancellation and teardown. Report the same observable outcomes as the AArch64 fixture for the supported operations. |
| 253 | Bring unified pipe and socket readiness to x86_64. | Run mixed readiness and descriptor-reuse tests and preserve timeout behavior during AP scheduling and concurrent disk work. |
| 254 | Add persistent OurHV guest inventory and lifecycle controls. | Register, inspect, pause and stop compatible guests after host reboot. Invalid profile changes leave a running guest and its previous configuration usable. |
| 255 | Add storage-efficient OurHV guest cloning. | Start two guests from one verified base with independent overlays. A stopped clone can be reclaimed, and an interrupted clone leaves no runnable partial entry. |

[Descriptor conformance and OurHV inventory](../architecture-parity-and-guest-inventory.md)

## Batch 52 · Preview release and adoption

| ID | Update or feature | Acceptance |
| --- | --- | --- |
| 256 | Ship a guided first-boot setup on HDMI and serial. | A fresh Pi operator can create an account, select a network and enter the desktop. Restarting halfway resumes setup and does not duplicate settings. |
| 257 | Qualify migration from the previous supported release. | Upgrade a populated installation with apps, accounts and data. Verify configuration retention, exercise rollback, and publish an explicit compatibility floor. |
| 258 | Publish a reproducible release bundle for each supported target. | Two clean environments build and verify matching payload identities and provenance. Record any environment-dependent differences that affect reproducibility. |
| 259 | Run an independent daily-use acceptance script. | A second operator uses current packages to install, browse files, edit a document, connect to the network, update and restore a backup. Publish issues and the exact artifact IDs. |
| 260 | Publish the OurOS 1.0 preview verdict and handoff. | Publish supported hardware and QEMU profiles, checks that passed, release-blocking gaps, installation and recovery steps, and hashes. Promote only candidates that satisfy task 211. |

[OurOS 1.0 preview handoff](../preview-handoff.md)

## Delivery order

1. Start with **211–215** and resume the open physical checks from **207–210** when equipment is available. Other work can proceed using host and QEMU fixtures.
2. Land **216–219** before qualifying new storage behavior in **220**. Use **220–225** to establish the Pi storage, USB and HDMI paths needed by the daily-use gate.
3. **226–235** and **236–240** can proceed in parallel. Land package metadata support in **236** before binding launcher discovery in **231** to installed app metadata.
4. Run **241–245** before the independent daily-use acceptance in **259**. Use **251** to establish the shared baseline before parity work in **252–253**. Build **255** on the VM inventory from **254**.
5. Integrate accounts, network setup and recovery in **256–257**. Run **258–259** before the preview verdict in **260**.

For each batch, record the tested revision, exact command, target and
evidence. Distinguish host tests, emulated qualification, and physical
observations. Preserve supported ABI, disk and checkpoint formats or
document and verify their migration. Package a checked Pi 5 ZIP and
manifest when OS inputs change.
