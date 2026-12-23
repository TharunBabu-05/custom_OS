# OurOS implementation batches

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

**Current batch:** RV64 userland parity. The remaining Pi 5 hardware gates are tracked below.

The [earlier implementation and verification plan](../implementation-plan.md)
records the original milestones and commit audit.

Work through the batches below in order. Each batch has five deliverables,
each with a verification gate. Mark a deliverable complete after its gate
passes and link the test result or UART capture. Keep hardware-dependent
items pending until the corresponding physical check passes. If hardware
is unavailable, finish the host and QEMU work in the batch and record the
specific equipment or firmware configuration still needed.

For each batch, run the affected tests and the shared cross-architecture
suite when kernel, storage, or userland behavior changes. Put any commands
the operator needs for Windows or OurOS directly in the handoff. Build and
verify a ZIP for each affected boot target and remove the generated raw
images after verification, except those needed for a scheduled flash. Leave
the changes and a number-free commit message for the maintainer to publish.

## Verification baseline

- Raspberry Pi 5 booted the signed A/B distribution into slot A at sequence 3.
  Automatic trial rejection and commit, USB reads, OurFS v7 integrity, and the
  `/data` sentinel passed. The follow-up run also passed RP1 DMA, the deferred
  GIC IRQ test, watchdog arm/feed/disarm, GEM loopback, and passive Wi-Fi scan.
  [Release acceptance](../rpi5-release-acceptance.md) · [Automatic trial capture](../../proofs/pi5-automatic-trial-health-2026-12-12.txt)
- The QEMU acceptance matrix passed shell, exec, fork, pipelines, and
  persistent storage on AArch64, RV64, and x86_64. The x86_64 suite also passed
  a 32 KiB transfer through seven stages. [Acceptance suite](../../scripts/test-cross-arch.py) · [x86_64 verification](../x86_64.md)
- The current Pi backlog starts with PAN after returning from EL0, the SPI
  and PWM MMIO discovery path, Bluetooth HCI transmit, and live RP1 MSI-X.
  Physical microSD and NVMe I/O need the corresponding peripherals.

## Batch 1 — Pi 5 regressions and hardware verification

| ID | Deliverable | Complete when |
| --- | --- | --- |
| 1 | Preserve PAN across EL0-to-EL1 returns in both boot-CPU and worker paths. | `pantest` passes after shell exit and an EL0 syscall/fault/preemption run. Checked user copies and process cleanup still pass in QEMU and on the Pi. |
| 2 | Fix RP1 SPI/PWM discovery and constrain register access to validated live PCIe windows. Honor device-tree status and check the full register span before access. | Host fixtures cover disabled nodes, invalid apertures, and valid translations. The Pi safely reports disabled or unavailable controllers and returns to the monitor. With enabled controllers, SPI loopback and PWM setup/restore pass on a test fixture. |
| 3 | Diagnose and fix the Bluetooth HCI UART transmit failure. Check firmware clock, reset, pin configuration, and UART status before changing the transport. | Host H4 tests pass, the Pi reads controller version after HCI reset on two runs, and the resource claims return to baseline. |
| 4 | Validate RP1 MSI-X discovery and prove live interrupt delivery on the supported Pi firmware layout. | The preflight identifies the live PCIe bus and doorbell window. A bounded peripheral IRQ test confirms delivery, acknowledgement, and route restoration. The unsupported path returns a diagnostic without changing claims. |
| 5 | Extend the Pi acceptance runner with named platform checks and offline UART replay. | The runner reports passed, failed, and skipped checks individually. Replay fixtures cover command failures and unavailable peripherals. A live run confirms slot A, USB and v7 health, the sentinel, and resource restoration. |

[Existing Pi harness](../../scripts/test-pi5-hil.ps1) · [Proof verifier](../../scripts/verify-proof.ps1) · [Platform driver plan](../platform-driver-plan.md)

### Batch 1 progress

| ID | Verified so far | Remaining gate |
| --- | --- | --- |
| 1 | QEMU and the December 12 Pi trial passed PAN after shell return, an EL0 fault, and four-core timer preemption. | Complete. |
| 2 | Host checks cover disabled nodes, live address translation and register bounds. The Pi returned to the monitor after both disabled-controller tests. | Verify enabled SPI loopback and PWM setup/restore. |
| 3 | `FIX6.ORB` passed H4 loopback. The first physical HCI probe received one byte and reported an H4 framing error. The second found transmitter-empty status unset. The resource claims returned to 8/16. | Diagnose the received byte and the UART state, then capture two successful controller-version reads. |
| 4 | Host tests cover temporary numbering, doorbell and vector readback, and rollback. The Pi passed the GIC software-edge test. During `FIX6.ORB`, all three optional preflight probes identified the running `usb0` xHCI controller and refused temporary configuration before `/boot` mounted. | Verify endpoint-generated MSI-X with the bridge, doorbell, and interrupt route active. |
| 5 | Replay checks slot identity, filesystem format, resource claims and repeated Bluetooth results. The `FIX6.ORB` trial mounted slot B with `tryboot=1`, then returned to slot A at sequence 3 with `tryboot=0`. The sentinel and zero open files matched before and after the trial. | Capture a complete named matrix after the Bluetooth fix. The manual `FIX6.ORB` transcript has two command-entry errors and omits some matrix steps. |

The [platform candidate ZIP](../../image_files/OurOS-Pi5-header-platform-verification.zip)
includes a standalone disk image and a signed kernel trial for the existing
A/B acceptance drive. QEMU staged the signed trial to B, verified the
destination kernel hash, and read the original v7 sentinel. The full disk
image is for fresh media. Use the signed trial to retain an existing A/B
volume.

## Batch 2 — Physical storage and release recovery

| ID | Deliverable | Complete when |
| --- | --- | --- |
| 6 | Verify microSD controller read/write, flush, and removal recovery. | QEMU and a designated spare card pass readback after reinsertion. USB boot and the release sentinel still pass afterward. |
| 7 | Verify external NVMe enumeration, identify, and block access through the shared driver. | The Pi detects a firmware-enabled M.2 endpoint. A scratch volume passes write, flush, reboot readback, and clean detach. The QEMU NVMe suite also passes. |
| 8 | Qualify OurFS v7 writable storage and interrupted-write recovery on spare Pi media. | The workload mixes writes, shared mappings, rename, and sync. After each controlled power cut, the journal replays, `fsck-v7` passes, and the durable files match the host reference. |
| 9 | Expand signed full-distribution upgrade coverage to interrupted staging. | Tests interrupt file copy and selector/state publication in both slot directions. Repeated recovery preserves the approved slot and sentinel. |
| 10 | Add read-only validation of A/B image layout and signed bundle compatibility to the packaging flow. | Automated checks reject missing `SLOTSTAT.BIN`, mismatched kernels/manifests, and incompatible data or exchange layouts before any physical write. |

[OurFS v7 format and recovery](../ourfs-v7.md) · [Concurrent v7 workload](../../scripts/test-v7-workload.py) · [Release test](../../scripts/test-release-qemu.py)

### Batch 2 progress

| ID | Verified so far | Remaining gate |
| --- | --- | --- |
| 6 | QEMU SDHCI read, write, flush and recovery passed. The backing image digest matched after restoration. | Repeat on a spare microSD card and verify readback after reinsertion. |
| 7 | QEMU NVMe block reads, writes, flush and queue wrap passed with the backing image restored. | Run discovery and scratch-volume I/O on the Pi 5 with an M.2 endpoint. |
| 8 | Eight QEMU stops during concurrent writes, shared mappings, rename and sync passed journal replay, offline filesystem checks and host SHA-256 comparison. | Repeat the workload and power-cut checks on separate Pi media. |
| 9 | A full 361-file install was interrupted during copying and succeeded on retry. QEMU also passed interrupted signed staging and commit in both slot directions, repeated recovery and sentinel retention. | Complete. |
| 10 | Packaging validates the factory layout, installer state and mirrors, v7 sentinel and both signed fixtures before publishing. Ten corruption cases pass in the host suite wired into CI. | Complete. |

The [storage and release acceptance ZIP](../../image_files/OurOS-Pi5-header-storage-release-acceptance.zip)
passed QEMU verification and a physical SanDisk USB boot. The Pi reported
firmware partition 1 with `tryboot=0`, slot A at sequence 1, the packaged
kernel digest, and the expected OurFS v7 sentinel. The physical storage
write and recovery gates remain listed above.

## Batch 3 — RV64 userland parity

| ID | Deliverable | Complete when |
| --- | --- | --- |
| 11 | Schedule normal RV64 U-mode work across both QEMU harts. | Foreground children and pipeline stages execute concurrently on distinct harts, and timer preemption and cleanup pass under `-smp 2`. |
| 12 | Add copy-on-write fork to the RV64 user runtime. | Parent and child share pages before writing, diverge after writing, and restore baseline page usage after stress and failed fork. |
| 13 | Connect RV64 VirtIO networking to the shared TCP stack and readiness ABI. | An EL0 client and server pass repeatable loopback and QEMU socket tests for connections, streaming, EOF, and readiness timeouts. |
| 14 | Build RV64 HTTP and TLS clients against that socket path. | A local fixture passes HTTP and HTTPS body verification. A mismatched certificate identity and a failed connection return errors with clean descriptor teardown. |
| 15 | Load RV64 PIE and shared runtime libraries. | QEMU runs one relocated PIE and two processes sharing a read-only library image. Invalid relocations are rejected and private writable pages remain isolated. |

[Current RV64 implementation and tests](../riscv64.md)

Task 12 passed on both RV64 boot formats. The tests exercised shared-page
copying, promotion after a child exits, isolation across protection changes,
cross-page syscall writes, repeated unmaps, and fork refusal at the depth
limit. The shell restored the allocator baseline. The updated RV64 build
also passed the shared shell, exec, fork, pipeline and persistence matrix
with AArch64 and x86_64.
[RV64 copy-on-write boot ZIP](../../image_files/OurOS-QEMU-RV64-cow.zip)

### December 14–20, 2026 plan

The week's priority is to run ordinary RV64 user processes on both QEMU
harts and carry the port from connected UDP to an EL0 TCP client and server.
The existing copy-on-write implementation is the memory isolation baseline.

| Date | Work | Acceptance |
| --- | --- | --- |
| Mon 14 Dec | Define per-hart execution state, trap ownership, and runnable-task handoff. Use the existing SBI worker for a bounded foreground child slice. | A normal EL0 child runs on the secondary hart and returns its status. The same program works with one hart. |
| Tue 15 Dec | Run eligible pipeline stages on both harts. Keep storage and other unsynchronized syscalls on the boot hart while defining how pipe readiness and cancellation cross harts. | Demonstrate overlapping EL0 execution on distinct harts and a hash-matched transfer larger than 32 KiB. Cover backpressure, early close, timeout, and cleanup. |
| Wed 16 Dec | Stress scheduling, timers, and copy-on-write. Run the shared boot, shell, and persistence matrix as a checkpoint. | Repeated fork and pipeline runs restore page and handle counts. Timer preemption works on both harts and the single-hart path still passes. |
| Thu 17 Dec | Connect RV64 VirtIO-net to the shared TCP stack. Wire connect, listen, accept, send, receive, and close for EL0. | A local QEMU fixture verifies streams in both directions, short reads, and orderly EOF. |
| Fri 18 Dec | Expose TCP descriptor readiness and exercise the same interfaces through an EL0 HTTP client. | Check readable and writable transitions, timeout, refused connections, and descriptor cleanup. Match the HTTP response body against the fixture. |
| Sat 19 Dec | If the TCP readiness checks pass, enable HTTPS against a local TLS fixture. Use remaining time for a static PIE relocation fixture. | HTTPS matches the expected body and rejects an incorrect certificate identity. The optional PIE fixture runs after relocation and rejects an out-of-range relocation. |
| Sun 20 Dec | Run both RV64 boot formats and the cross-architecture suite. Review CI output and package the verified build. | Archive the ELF, flat kernel, and boot disk with verified hashes. Update the capability notes and mark only the gates that passed. |

The five implementation deliverables are secondary-hart dispatch,
concurrent pipelines, TCP sockets, descriptor readiness with HTTP, and
HTTPS. If the scheduler or networking gate fails, use the reserved
verification time to resolve it before adding HTTPS or PIE. Full
shared-library loading follows the PIE fixture. Pi Bluetooth, live MSI-X,
and the spare-media write tests remain open hardware gates. The planned
RV64 checks run in QEMU and require no Pi reflash.

The RV64 ELF and flat-image boots verified secondary-hart child dispatch,
overlapping pipeline execution, and timer preemption on both harts. The
single-hart flat boot also passed. The SMP fixture streams 48 KiB through
4 KiB pipes three times and checks early close and deadline expiry. Fork
and shell exit return page and handle counts to baseline.

The network tests verified numbered TCP readiness and half-close on
loopback, a 1,733-byte echo through QEMU's user-mode network, and cleanup
after a closed-port connection failure. HTTP and HTTPS returned the same
fixture body. HTTPS rejected a mismatched certificate hostname. The
cross-architecture matrix passed shell, exec, fork, pipelines, and
persistence on AArch64, RV64, and x86_64.

Tasks 11, 13, and 14 passed. Task 15 passed the static PIE relocation and
out-of-range rejection checks. Batch 6 completed its shared-library checks
with two clients sharing the RV64 `libuos.so` image.
[Verified RV64 SMP and networking ZIP](../../image_files/OurOS-QEMU-RV64-smp-network.zip)

## Batch 4 — AArch64 concurrency and storage scale

| ID | Deliverable | Complete when |
| --- | --- | --- |
| 16 | Move selected VFS mutations to worker CPUs with explicit lock ordering. | Four-CPU tests overlap independent operations, serialize conflicting paths, and restore the baseline handle and page counts. |
| 17 | Extend worker-side pipe, local-socket, and readiness processing. | Four-CPU tests cover backpressure, peer closure, wakeup, and cancellation while recording work completed off CPU 0. |
| 18 | Extend safe EL1 preemption and deferred driver processing. | A bounded I/O workload and CPU-bound task run together without starving deadlines, and the worker IRQ and resource accounting returns to baseline. |
| 19 | Grow writable OurFS v7 files beyond the current 2 MiB ceiling. | Large sparse and contiguous files support random writes, truncate, and integrity verification. The crash harness exercises allocation and journal limits, with space reclamation checked after unlink. |
| 20 | Improve buffered I/O and shared-mapping coherency on v7. | Competing descriptor and `MAP_SHARED` writes have defined visibility. `fsync` and `msync` report failures and retain acknowledged contents across simulated cuts. |

[Core VM and SMP](../core-vm-smp.md) · [OurFS v7 limits](../ourfs-v7.md)

## Batch 5 — Standalone Pi desktop and devices

| ID | Deliverable | Complete when |
| --- | --- | --- |
| 21 | Qualify USB storage, keyboard, and mouse behind a single USB 2 hub on the Pi. | Shell input, mouse buttons and wheel, unplug/reconnect, and subsequent USB reads all pass with the same attached hub. |
| 22 | Bring up an interactive HDMI desktop on the Pi. | The Pi starts the desktop, accepts keyboard and mouse input, and opens and resizes a terminal without relying on serial input. |
| 23 | Add a native Pi audio playback path using a supported USB Audio Class device. | A physical device plays a known PCM stream. Repeated playback and disconnect/reconnect restore DMA and endpoint resources. QEMU audio tests also pass. |
| 24 | Verify wired IPv6 neighbor discovery and SLAAC on the Pi. | With a local router fixture, the Pi receives advertisements, configures an address, resolves a neighbor, and completes a local IPv6 exchange. |
| 25 | Qualify supervised Wi-Fi reconnect and DHCP recovery. | A controlled access-point outage and return restore the lease and local traffic without leaking driver claims or changing persisted data. |

[Local console and desktop](../hdmi-framebuffer.md) · [Background networking](../background-networking.md)

## Next implementation plan

[Tasks 26–45](next-20-tasks.md) cover RV64 shared libraries, multicore I/O,
OurFS v7 write scale, and release verification.
