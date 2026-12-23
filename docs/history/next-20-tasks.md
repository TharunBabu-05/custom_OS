# OurOS implementation plan

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

This plan starts from `dd7afea`, the RV64 dual-hart and HTTPS milestone.
The next 20 tasks close the RV64 shared-library gap, improve multicore I/O,
scale OurFS v7 writes, and make release verification easier to reproduce.
The IDs continue from the [implementation batches](implementation-batches.md).
Tasks 27–28 cover the remaining shared-library checks for task 15. The
multicore and storage batches define narrower milestones for the work already
tracked in tasks 16–20.

## Batch 6 — RV64 runtime parity

| ID | Task | Verified when |
| --- | --- | --- |
| 26 | Randomize RV64 static PIE placement using VirtIO RNG. Validate each permitted load base against the image, stack, and mapping ranges. | Repeated execs produce distinct bases with entropy available. The static PIE fixture relocates correctly at each base, and entropy-unavailable boots follow a documented policy. |
| 27 | Load a read-only RV64 `libuos.so` from `/boot/lib` using the existing ELF planner and a bounded `DT_NEEDED` loader. Support the relocations emitted by the selected toolchain. | Two independent EL0 programs call a library function. Missing libraries, incompatible ELFs, and unsupported relocations fail cleanly. Statically linked programs still run. |
| 28 | Share resident RV64 library text and rodata across processes. Keep library data private and apply final mapping permissions after relocation. | Two concurrent clients share read-only physical pages, can write distinct global values, and restore page counts after normal exit and failed launch. The same fixture passes on one and two harts. |
| 29 | Replace RV64 TCP readiness busy polling with IRQ- and deadline-driven waits. | An idle socket wait parks the hart or runs another runnable stage. TCP echo, HTTPS, close, and timeout all pass with bounded wakeups. |
| 30 | Mount and write checked OurFS v7 `/data` on RV64 through VirtIO block. | RV64 replays a committed journal on a scratch image, passes create, rename, and sync, and reopens the files after reboot. Existing v5 images still boot. |

Do 27 before 28. Use 26 to exercise the existing relative relocation path
before adding library symbols. Tasks 29 and 30 can progress independently.
[RV64 runtime and tests](../riscv64.md) · [Shared ELF planner](../../kernel/process/elf_app.c)

### Batch 6 verification

| ID | Result |
| --- | --- |
| 26 | Complete. Repeated launches relocated at distinct addresses with VirtIO RNG. Both no-RNG boots used the fixed base. |
| 27 | Complete. Two clients called into `/boot/lib/libuos.so`. Missing libraries, wrong-architecture libraries, and unsupported relocations failed cleanly. The static app regression passed. |
| 28 | Complete. One- and two-hart runs verified sharing of text and rodata, private globals, text write protection, and allocator cleanup. A partial pipeline launch also released its mappings. |
| 29 | Complete. QEMU verified parked TCP waits, pipeline wakeups, timeout, half-close, wire echo, and HTTPS with hostname verification. |
| 30 | Complete. A writable boot replayed a committed v7 journal, wrote and renamed files, and synchronized them. A read-only reboot reopened the files, and offline `fsck-v7` verified the disk and empty journal. The v5 boot and persistence regression passed. |

The verified QEMU ZIP contains the kernel ELF, flat kernel, and separate v5
and v7 boot disks. Both extracted disks booted. The extracted v5 disk ran
the shared-library pipeline, and the extracted v7 disk retained a write
across reboot.
[RV64 shared-runtime ZIP](../../image_files/OurOS-QEMU-RV64-shared-runtime.zip)

## Batch 7 — Multicore I/O and scheduling

| ID | Task | Verified when |
| --- | --- | --- |
| 31 | Define the AArch64 VFS and open-file lock order and add debug checks at worker entry points. | Four-CPU QEMU exercises lookup, shared offsets, and close with lock checks enabled. A host test verifies that inverted acquisition is detected. |
| 32 | Allow worker-local create and unlink in RAMFS with explicit directory and inode lifetimes. | Independent workers mutate separate directories concurrently. Same-name creation has one winner, and open handles remain valid through unlink with clean teardown. |
| 33 | Make worker-side pipe and local-socket waits safe across close, timeout, and reused descriptor slots. | Four-CPU tests cover full and empty queues, peer close, cancellation, and descriptor reuse. Each waiter receives the correct event and all references return to baseline. |
| 34 | Dispatch bounded VirtIO completion batches to AArch64 workers and measure timer delay under I/O load. | A storage and Ethernet workload records completions off CPU 0. Timed EL0 work stays within a recorded latency budget and shutdown restores queue and IRQ claims. |
| 35 | Diagnose the intermittent x86_64 `X86SMP.ELF` failure from the previous verification run. Add per-check diagnostics and repeated runs. | The failing subcheck can be identified from UART. Fix the observed cause and pass 20 consecutive four-CPU QEMU runs with one run under concurrent host CI load. |

Do 31 before 32–34. Task 35 can run alongside the AArch64 work.
[Core VM and SMP](../core-vm-smp.md) · [x86_64 runtime](../x86_64.md)

### Batch 7 verification

| ID | Result |
| --- | --- |
| 30 | Regression passed. RV64 replayed a committed v7 journal, reopened synchronized updates, and passed offline `fsck-v7` and v5 boot tests. |
| 31 | Verified. Host tests rejected lock inversion. Four-CPU QEMU passed worker file reads, cursor and descriptor checks, and cleanup in both cache profiles. |
| 32 | Verified for the worker `/tmp` path. Two jobs pinned to distinct CPUs created directories and small files, exactly one won the same-name mkdir, and an open reader retained the old inode across unlink and recreation. Namespace updates share a lock. |
| 33 | Verified. The four-CPU fixture covered a full pipe, writable wakeup, timeout, peer close, and `dup2` reuse with an old `poll` and event wait outstanding. The pipeline suite also passed cancellation and cleanup. |
| 34 | Verified in QEMU. The tested run recorded 192 block batches and one Ethernet RX batch on each of three workers. The 4 ms EL0 sleeps stayed within the 200 ms budget under the I/O workload. Teardown restored descriptor and resource counts. |
| 35 | Verified. Diagnostics reproduced a missing Ring 3 APIC sample on boot six. The revised test uses bounded user-mode work between samples. Twenty four-CPU QEMU boots passed, including two guests under concurrent load, and the full x86 boot suite passed. |

[Pi 5 header image ZIP](../../image_files/OurOS-Pi5-header-worker-io.zip) ·
[RV64 regression ZIP](../../image_files/OurOS-QEMU-RV64-storage-regression.zip) ·
[x86_64 SMP ZIP](../../image_files/OurOS-QEMU-x86_64-smp-verified.zip)

## Batch 8 — OurFS v7 write scale and durability

| ID | Task | Verified when |
| --- | --- | --- |
| 36 | Replace whole-file extent replacement for a small positioned write with copy-on-write updates to the affected blocks and tree paths. | A 4 KiB edit rewrites a bounded number of data and index blocks. Reflinks retain their original contents, and injected interruptions recover the old or complete new bytes. |
| 37 | Support at least 16 MiB writable files on adequately sized v7 volumes. Preserve sparse offsets and bounded journal transactions. | Scratch images pass sequential creation, random patches, sparse growth, truncate, reboot, hash comparison, and offline `fsck-v7`. |
| 38 | Report v7 allocation usage and make low-space outcomes consistent for writes and snapshot staging. | Controlled out-of-space cases preserve committed data, report the expected errors, and reclaim staging allocations. Reported free space agrees with the offline bitmap check. |
| 39 | Make buffered writes and VFS `MAP_SHARED` mappings use a coherent v7 view. Define how `fsync` and `msync` surface writeback failures. | Two processes observe writes in both directions. Simulated cuts retain acknowledged updates and injected write failures reach the caller. |
| 40 | Add a cross-architecture disk interchange fixture for checked v7 volumes. | AArch64, RV64, and x86_64 take turns opening and updating the same scratch image. The host validates file bytes and metadata after every handoff. |

Do 36 before 37 and 39. Task 40 depends on the RV64 v7 mount in task 30.
Use sparse host files and disposable QEMU disks for recovery tests.
[OurFS v7 format and recovery](../ourfs-v7.md) · [Crash workload](../../scripts/test-v7-workload.py)

| ID | Verified result |
| --- | --- |
| 36 | A 4 KiB edit to a reflink of a 16 MiB file took 22 sector writes and flushes combined. All 22 injected cuts recovered the old or new block and left the source unchanged. |
| 37 | The host test created a 16 MiB file sequentially, applied positioned patches, truncated and regrew it sparsely, and compared the full hash after reopening. QEMU rebooted with a 16 MiB sparse file whose host hash and fsck check passed. |
| 38 | An exhausted write and interrupted snapshot staging preserved committed data and allocation counts. The mounted space report matched offline fsck on the scratch volume. |
| 39 | Two processes observed shared-map and buffered writes in both directions. Separate QEMU cuts after `fsync` and `msync` preserved the acknowledged bytes. Both calls reported ENOSPC and injected block errors, with the prior bytes retained. |
| 40 | AArch64, RV64, x86_64 and AArch64 again updated one checked v7 partition. A host reader confirmed the bytes, owner UID 1234, group GID 456 and mode 0640 after every handoff. |

[Host v7 regression](../../tests/ourfs_v7_host.c) ·
[QEMU scale and interchange test](../../scripts/test-v7-scale.py) ·
[Pi 5 ZIP](../../image_files/OurOS-Pi5-header-v7-scale.zip) ·
[RV64 ZIP](../../image_files/OurOS-QEMU-RV64-v7-scale.zip) ·
[x86_64 ZIP](../../image_files/OurOS-QEMU-x86_64-v7-scale.zip)

The ZIPs contain fresh 64 MiB v7 data partitions with shared extent paths
enabled. Physical Pi 5 verification remains pending for this build.

## Batch 9 — Verification and release packaging

| ID | Task | Verified when |
| --- | --- | --- |
| 41 | Split cross-architecture CI verification so each target reports its build result and UART logs independently. | A failing target uploads its diagnostics and leaves the other target results available. The combined matrix reports failures and unsupported capabilities explicitly. |
| 42 | Publish a release manifest alongside each ZIP with the source revision, architecture, filesystem format, and ZIP and payload hashes. | Independent verification identifies the matching source revision and accepts the recovered payloads. A swapped kernel, wrong architecture, or damaged archive is rejected. |
| 43 | Test successive signed Pi A/B upgrades with a signer rotation and an interrupted staging attempt. | QEMU recovers the known-good slot after interruption, retains the v7 sentinel, accepts a new-key bundle, and rejects a subsequent stale-key bundle. |
| 44 | Reverify the latest Pi 5 release on the existing USB installation with the direct USB keyboard and UART. Capture release slot, storage, PAN, and resource cleanup evidence together. | One saved transcript ties the candidate hash and firmware-selected partition to the mounted slot, keyboard reconnect, `storagetest`, `datacheck`, `pantest`, and unchanged sentinel. Replay validates the transcript. |
| 45 | Package and independently boot the final build of each changed target from its ZIP. | Extracted payload hashes match the manifest, the packaged disks boot and pass their acceptance suites, and temporary raw images are removed after verification. |

Tasks 41–43 run on host and QEMU. Task 44 needs the Pi, the existing USB
installation, the keyboard, and UART. It uses the signed trial workflow to
preserve `/data`. No separate microSD card, NVMe drive, or HDMI display is
needed for this batch. Task 45 follows the target acceptance checks.
[Verification workflow](../../.github/workflows/verify.yml) · [Pi release acceptance](../rpi5-release-acceptance.md)

| ID | Release verification |
| --- | --- |
| 41 | AArch64, RV64, x86_64 and Pi 5 release checks have independent CI jobs and UART artifacts. The summary was exercised locally with passing, failed and missing targets. |
| 42 | Each new release ZIP has a detached manifest. The host verifier accepted matching source inputs and rejected a damaged ZIP, a substituted kernel and the wrong architecture. |
| 43 | QEMU committed a release signed by the original key, persisted the signer rotation, recovered interrupted staging on the known-good slot, committed the new signer's release and refused a subsequent bundle from the retired signer. The v7 sentinel survived. |
| 44 | The release-specific replay checker accepts a complete capture and rejects missing reconnect, bad partition, changed kernel hash, changed sentinel and cleanup failures. Pending a fresh Pi 5 capture from the existing USB A/B installation. |
| 45 | The AArch64, RV64 and x86_64 acceptance guests booted from verified ZIP payloads and retained v7 writes across reboot. The packaged guests exchanged the same v7 partition. Pi A/B disk-state checks run in QEMU, with hardware boot covered by task 44. |

[Manifest verifier](../../scripts/release-manifest.py) ·
[Release package runner](../../scripts/test-release-package.py) ·
[Pi 5 release capture checker](../../scripts/pi5-release-proof.py)

[Pi 5 A/B ZIP](../../image_files/OurOS-Pi5-header-AB-release.zip) ·
[AArch64 ZIP](../../image_files/OurOS-QEMU-AArch64-release.zip) ·
[RV64 ZIP](../../image_files/OurOS-QEMU-RV64-release.zip) ·
[x86_64 ZIP](../../image_files/OurOS-QEMU-x86_64-release.zip)

Work through one batch of five at a time. Mark a task complete after its
stated checks pass. Record the test revision and link the logs or Pi capture.
Each completed batch ends with a verified ZIP for the affected OS targets and
a commit message. The repository owner handles the push.

The next phase continues with [tasks 46–85](next-40-tasks.md).
