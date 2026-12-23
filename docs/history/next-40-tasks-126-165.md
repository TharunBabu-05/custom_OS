# OurOS roadmap · tasks 126–165

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

Continued in [tasks 166–210](next-45-tasks-166-210.md).

The next eight batches turn the existing release tools, filesystem, architecture
ports, networking and desktop into a daily-use system with repeatable recovery.
Start with CI because each later batch depends on trustworthy results. The
[physical acceptance tasks 121–125](../pi5-release-handoff.md) stay open and can run
alongside this plan once the equipment is available. Host and QEMU work can
start immediately.

## Batch 26 · CI gates and failure diagnosis

| ID | Task | Acceptance |
| --- | --- | --- |
| 126 | Add a clean-runner dependency preflight. | Check the PowerShell version, GCC, Clang and LLVM tools, QEMU targets, and Python dependencies before starting guest tests. An empty tool cache passes after bootstrap. A deliberately missing executable fails at preflight with its path and package name. |
| 127 | Make the USB desktop tests wait for observable guest state. | Run direct-port and hub cases separately. Wait for device, focus and window state before injecting input. Report keyboard reconnect, pointer redraw, and wheel support individually. Check wheel delivery with a wheel-capable fixture and stable motion with a three-byte boot mouse. |
| 128 | Split the long Windows verification job into independent test groups. | Build one verified fixture set and share it across boot/platform, storage, userland and network jobs. Give every writable test its own copy. Prove that an intentional failure in one group still allows the others to finish and publish logs. |
| 129 | Report release qualification separately from image boot. | A failed SDK, zlib, or signed package gate marks the target unqualified even when its image boots. The release summary identifies the failing subcheck and distinguishes missing results from completed failures. |
| 130 | Give slow and intermittent checks a reproducible entry point. | A developer can rerun a named test group with the original fixture hash, command, seed where applicable, and timeout. Twenty repeated runs of the QEMU USB input and v7 snapshot fixtures yield a pass/fail tally with evidence for each failure. |

Do 126 and 127 first. Use 129 to keep release claims accurate while 128 and 130
make failures quicker to reproduce.

`windows-fixtures` builds and verifies the common disk, kernel, and guest
fixtures. Four Windows groups verify the archive hash and work in separate
runners. To rehearse failure isolation, dispatch `OurOS verification` with
`fail_group=storage`. The storage job should fail with an uploaded
`injected.log`. The other groups should finish and upload their own logs.
The hosted rehearsal is pending.

After building the handoff kernel, run the repeat harness with a verified
regular Pi disk fixture that has a final `/data` partition. The following
runs 20 USB direct-port cases, 20 hub cases, and 20 v7 snapshot cases.

```powershell
python scripts/test-ci-repeat.py all build/ci-fixture/disk.img --runs 20 --jobs 4 --timeout 150 --host-compiler $env:OUROS_HOST_CC --output build/ci-repeat
```

Use `usb` or `storage` to select one group. Repeat with the same arguments,
a fresh output path, and `--match build/ci-repeat/report.json` to enforce the
original image, kernel, tools, and run settings. The fixtures use fixed test
data. Each iteration records its command, elapsed time, result, and logs.
The local campaign passed all 60 runs. The emulated wheel check uses the
separate VirtIO pointer fixture in `test-qemu-devices.py --only desktop`.

## Batch 27 · Restore and rollback for installed systems

| ID | Task | Acceptance |
| --- | --- | --- |
| 131 | Inventory an existing Pi installation from a regular disk image. | An offline command reports both slot hashes, active and pending sequences, mounted-data format, and partition boundaries. It rejects inconsistent state records with a diagnostic and leaves the image byte-for-byte unchanged. |
| 132 | Make a portable, file-level v7 export and restore. | Restore into a different-sized volume. Sparse holes, supported permissions, and hard-link groups survive. A manifest verifies the namespace and file hashes, and the tool reports metadata it cannot translate. |
| 133 | Add a guarded data-schema migration path for signed upgrades. | Exercise a backward-compatible migration and a migration that must defer until commit. A failed health check leaves the known-good slot able to open its data. Recovery after interruptions can repeat safely. |
| 134 | Create a rescue boot profile with read-only defaults. | A QEMU fixture with a damaged application, an invalid journal, or an interrupted trial reaches the rescue monitor. Diagnostics and export work before any writable mount. Repairs require an explicit operator command. |
| 135 | Rehearse full disaster recovery on a blank disk. | Recreate the boot slots and restore the latest verified file-level backup. Boot and authenticate, verify configuration and data hashes, and open a signed application. Publish recovery time and a list of restoration limits. |

Use 131 to capture the starting state, 132 as the backup input, and 134 to
exercise the recovery steps in 135.

See the [Pi 5 recovery guide](../pi5-disaster-recovery.md) for the inventory,
logical backup, signed migration and read-only rescue procedures.

## Batch 28 · OurFS maintenance under load

| ID | Task | Acceptance |
| --- | --- | --- |
| 136 | Add inode and block quotas scoped to a v7 subtree. | Two accounts write concurrently at different limits. Append, reflink, and rename across quota boundaries follow documented accounting. After reboot, fsck agrees with the charged usage. |
| 137 | Make snapshot retention and space use visible. | A monitor or EL0 tool reports snapshot roots, shared and exclusive storage, pending reclamation, and free space. Compare the totals against an independently inspected fixture. |
| 138 | Add bounded online reclamation for deleted snapshots. | Delete a large snapshot while another process writes and syncs a separate file. A recorded batch budget bounds reclamation work. The recovered volume finishes interrupted cleanup and reuses the released space. |
| 139 | Add read-only v7 block ownership inspection to fsck. | For a known inode or physical block, report owning files, sharing, and journal or bitmap involvement. An intentionally damaged fixture identifies the first inconsistent structure without changing any bytes. |
| 140 | Qualify v7 on a multi-gigabyte sparse test volume. | Place allocated extents on both sides of the 4 GiB boundary. Append, rename, scrub and reopen with independent hashes. Report the maximum file and volume sizes actually exercised. |

Build accounting visibility in 137 and 139 before interpreting quota and
reclamation results. Keep all destructive fixtures on scratch images.

The [OurFS v7 guide](../ourfs-v7.md) documents quota charging, snapshot
reclamation and fsck inspection. CI runs the AArch64 maintenance suite on
scratch media, including a sparse 5 GiB volume with a 128 MiB file.

## Batch 29 · Multi-architecture application contract

| ID | Task | Acceptance |
| --- | --- | --- |
| 141 | Publish a machine-readable SDK capability table per target. | Build the same tests for AArch64, RV64 and x86_64. Each capability reports a passing behavior, a documented unsupported result, or a failure. CI catches declarations that disagree with the guest. |
| 142 | Align positional vectored I/O across all three ports. | A single SDK binary source verifies 64-bit offsets, short transfers, zero-length vectors, offset preservation and bounds errors. Data remains readable after reboot and cross-target handoff. |
| 143 | Align file-lock behavior across all three ports. | Run the same two-process matrix for shared and exclusive byte-range contention, interruption, close, and fork semantics. A blocked waiter progresses after release and no lock survives its documented lifetime. |
| 144 | Port the upstream zlib workload to RV64 and x86_64. | Each target runs the original example and writes a persistent compression fixture. The host independently decompresses all three outputs and verifies their source hash. Report runtime linkage per architecture. |
| 145 | Package and verify one multi-architecture user service. | The same signed catalog installs the appropriate executable on all three targets. An architecture mismatch fails cleanly. The service reopens configuration written on another target and produces the same result. |

Use 141 to scope gaps before implementing 142–145. Keep the existing syscall
numbers frozen and version any unavoidable ABI extension.

The [host SDK guide](../../user/sdk/README.md) documents the capabilities and
the portable signed service installer. CI runs the guest matrix while
moving the same v7 data partition across the three targets. The shared
record-lock test covers v7 byte ranges, fork ownership, signal interruption,
and waiter progress after the owner closes its descriptor.

## Batch 30 · Cancellation and memory-pressure behavior

| ID | Task | Acceptance |
| --- | --- | --- |
| 146 | Add a process-group cancellation token for queued kernel I/O. | Cancelling a group unblocks pipe, local socket and disk waiters. Operations already published keep their documented result. Every request produces one completion even if cancel and completion race. |
| 147 | Add VM pressure telemetry and reclaim thresholds. | Expose resident, shared, pinned, dirty and swapped counts in a stable report. A controlled workload shows reclaim before OOM and reconciles the final counters with the baseline. |
| 148 | Charge process-tree limits for pinned I/O buffers. | Pin buffers through mmap and async I/O while another tree runs normally. Limits trigger the documented error, and cancellation, unmap, and exit return the exact aggregate charge. |
| 149 | Verify worker CPU park during active I/O drain. | Park and resume workers with outstanding disk, pipe and socket operations. The system either completes or migrates each request once. Test affinity and blocked-task cleanup across 100 controlled cycles. |
| 150 | Add a reproducible mixed-load latency gate. | Run foreground shell commands alongside storage writeback, network traffic and memory pressure. Report p50/p95/p99, operation counts and per-CPU work. Compare only matching environments with explicit regression budgets. |

AArch64 exercises this batch in `scripts/test-io-pressure.py`. It boots an
isolated OurFS v7 scratch image and keeps the supplied fixture intact.

- `UOS_CGROUP_CANCEL_IO` interrupts current pipe, local-stream and ring
  waiters in the caller's resource group and descendants. The broker keeps
  published results and emits one `EINTR` completion per remaining entry in
  the accepted batch. Positioned disk requests waiting behind a blocked ring
  entry can be cancelled. A synchronous block request already executing
  reaches its normal result before the broker accepts the cancellation.
- A blocked ring charges one page per distinct mapped virtual page in the
  accepted batch, including a mapped ring itself. Those mappings resist
  eviction, compaction, unmap and protection changes until the wait ends.
  Quota rejection completes the queued entries with `ENOMEM`.
  `UOS_CGROUP_IO_INFO` exposes current, peak and rejected pin charges.
- `vmpressure [LOW HIGH]` reports explicit VM mapping counts and cumulative
  reclaim events. Resident and shared counts refer to mappings per address
  space, dirty counts refer to their mapped pages, and pinned counts refer to
  outstanding I/O charges. A demand fault below the low watermark can reclaim
  up to four pages toward the high watermark before taking the usual fault
  and OOM path. The QEMU workload raises the watermarks to force reclaim.
- `iopark 100` parks and resumes one worker at a broker safe point during
  each of 100 blocked batches. The workload verifies CPU affinity, preserved
  published results, FIFO cancellation and completion, and pin cleanup.
- The mixed-load JSON records guest-clock shell spawn-to-exit p50/p95/p99,
  synchronized storage writes, echoed TCP bytes, page touches, evictions,
  and scheduler dispatches per CPU. CI records a fresh baseline and checks a
  repeat on the same runner. A saved baseline can also be passed explicitly.
  The gate rejects mismatched environments and allows the greater of 5 ms or
  25%, 35%, and 50% growth for p50, p95, and p99 respectively.

## Batch 31 · Networking and long-running services

| ID | Task | Acceptance |
| --- | --- | --- |
| 151 | Add graceful listener drain to supervised services. | Start a new HTTP listener generation while the old one finishes accepted requests. New connections transition within a bounded interval, old requests can finish, and a startup failure retains the prior listener. |
| 152 | Support hostname connection fallback across IPv4 and IPv6. | A local dual-stack fixture exercises a slow first family, a successful alternate family, and failure of both. A verified HTTPS exchange uses the original hostname and respects the caller's deadline. |
| 153 | Add TCP service receive and connection quotas. | Multiple local peers exercise per-service connection limits and queue backpressure. An independent listener remains responsive, and normal clients can reconnect promptly after capacity returns. |
| 154 | Add a PCAP-based network regression report. | Associate guest TCP/UDP counters with a local packet capture and show negotiated options, retries, and timing. Record capture and guest-log hashes and use a controlled fixture with known packet counts. |
| 155 | Exercise HTTPS and SSH service deployment across reboot. | Install signed service configurations with local fixture credentials, restart the guest, and reconnect from stock host clients. Check clean shutdown, bounded logging, credential file permissions and a denied unauthorized session. |

Run entirely on local QEMU peers. Keep fixture keys and host credentials out of
committed evidence.

- `svc roll OLD CANDIDATE PORT ELF [arguments]` stages a named successor on
  the same IPv4 port. Binding a numbered TCP listener marks readiness. The
  supervisor publishes it atomically at the next service refresh. A failed or
  timed-out startup leaves the current listener in place. Existing accepted
  connections keep their original service and deadlines. Inspect the candidate
  with `svc status CANDIDATE`.
- Hostname connections retain the caller's absolute deadline and TLS hostname.
  IPv6 gets a short head start. The IPv4 candidate can connect while IPv6
  remains pending, and the client closes the unused socket.
- `uos_nfd_tcp_listen_config` bounds concurrent admissions and advertised
  receive space. It divides the receive budget between connection slots.
  `UHTTPD.ELF` accepts `limits=CONNECTIONS:BYTES` in its optional argument.
- `scripts/test-network-services.py` writes a local PCAP and a JSON report
  containing guest counter deltas, wire counters, SYN options, retries, timing
  and hashes. It also verifies the signed HTTPS and SSH packages and their
  configuration after reboot, using stock clients and scratch-only keys.
  The test relaunches the installed listener configurations on each boot.

## Batch 32 · Desktop and developer workflows

| ID | Task | Acceptance |
| --- | --- | --- |
| 156 | Save and restore an OurGUI workspace. | Reopening the session restores app window positions, layout, and startup paths. Missing apps and corrupt workspace records are reported without preventing desktop startup. |
| 157 | Add a shared desktop file-open and save dialog. | The editor and image viewer use the same keyboard and pointer navigation. Cancellation leaves the current document unchanged, and a failed write preserves the previous file. |
| 158 | Add editor recovery for unsaved changes. | A QEMU cut during an autosave leaves the original intact and a recoverable buffer or prior checkpoint. Large files, renamed sources, and conflicting edits display an explicit recovery choice. |
| 159 | Run a graphical development session from a pinned workspace fixture. | Open source, edit and save, compile in a PTY, launch the resulting application, and view its output. Verify file hashes after reboot and capture key screen checkpoints. |
| 160 | Verify desktop scaling and text clarity on three modes. | Golden comparisons cover 800×600, 1280×800 and 1920×1080 with readable menus, unclipped dialogs and correct input coordinates. Exercise unplug/replug after resize and measure redraw coverage. |

Keep visual QEMU checks separate from the pending physical HDMI sign-off.

## Batch 33 · OurHV operations and release candidate

| ID | Task | Acceptance |
| --- | --- | --- |
| 161 | Add resource envelopes for OurHV guests. | Limit memory, vCPUs and attached devices per VM. Repeated create and destroy cycles return all host resources, and one guest exceeding its quota leaves its sibling running. |
| 162 | Make checkpoint compatibility explicit before restore. | A checkpoint inventory records VM geometry, virtual devices and backing image identities. A mismatched device or disk is refused before starting a vCPU, and a compatible checkpoint resumes with expected state. |
| 163 | Add read-only base disks with disposable guest write overlays. | Two guests boot from the same base. Writes persist only in each guest's overlay. Reopen and validate the published overlay after interruption, then confirm the base hash is unchanged. |
| 164 | Rehearse an installation-to-recovery release candidate without hardware. | A clean workspace verifies the archives, installs the SDK and a signed app, recovers an interrupted upgrade, and restores data from backup. Publish the actual per-target results and link the separate physical status. |
| 165 | Publish one release qualification report from CI artifacts. | Include source revision, toolchains, feature flags, image and ZIP hashes, correctness and latency results, and outstanding hardware checks. A missing required job or mismatched artifact prevents a qualified verdict. |

Use 161–163 for the virtualization scenarios in 164. Build 165 on the
qualification results from 129 and the target capability table from 141.

## Delivery

Work in batches of five. For each batch, run the affected checks and the ABI and
documentation gates. Record the commit, test environment, exact acceptance
scope, and paths to the evidence. When OS inputs change, build the affected
image, verify its ZIP and manifest, and keep the ZIP for handoff. The
repository owner handles GitHub pushes.
