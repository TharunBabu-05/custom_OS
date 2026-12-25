# Remaining operating-system work

The [462-471 modularization, SMP and architecture parity roadmap](history/next-10-tasks-462-471.md)
records the current implementation and remaining acceptance work.
The [451-460 stability, ABI v1.1 and portability roadmap](history/next-10-tasks-451-460.md)
and [441-450 POSIX runtime compatibility roadmap](history/next-10-tasks-441-450.md)
extend the [431-440 shell and filesystem tools roadmap](history/next-10-tasks-431-440.md), which
builds on the [371-430 implementation roadmap](history/next-60-tasks-371-430.md).
Earlier batches remain documented in the [261-310 roadmap](history/next-50-tasks-261-310.md)
and [OurOS 1.0 preview roadmap](history/next-50-tasks-211-260.md).

The [implementation batches](history/implementation-batches.md) track upcoming work in
five-feature batches with verification gates.

OurOS runs a serial shell, protected EL0 applications, and bounded persistent
storage. EL0 workloads can use four CPUs and complete selected scalar syscalls
on each CPU. The boot CPU handles shared process state and drivers. The
MMU, exceptions, GIC/timer IRQs, cooperative kernel tasks, preempted user
programs, USB writes, ELF loading, and checked system calls have Pi
evidence. The Pi verified secondary worker startup,
same-boot recovery, cancellation, shutdown, and interprocessor
interrupts. The Pi passed shared work queues and remaps with parked
workers. The Pi passed Phase 46 worker leases with three workers and one
parked core. The Pi verified Phase 47 constrained page allocation, trimming
and cleanup. The Pi passed Phase 48 system statistics and timer sampling.
The Pi verified Phase 49 process history, ring wraparound, and cleanup.
The Pi passed Phase 50 process timers and service cleanup. Phase 51 adds
TCP and UDP readiness to the same EL0 wait set. The Pi passed the wired UDP
test. Phase 52 adds a shared deadline-aware TCP runtime, verified on the
Pi with the wired TCP echo. The Pi passed Phase 53 TCP write half-close
and the final reply after FIN. Phase 54 adds transport session statistics,
owned socket snapshots and the `netstat` command. The Pi passed the idle
snapshot and permission checks. Phase 55 adds RP1 Ethernet carrier
monitoring, socket teardown on loss and automatic restart on reconnection.
The Pi passed carrier recovery and TCP half-close. Phase 56 adds bounded
UDP probes, retry reporting and a Windows batch echo listener. The Pi
matched all three probes. The Phase 57 hardware retest passed the UDP
batch with zero repeats or queue drops and the 16 KiB TCP half-close.
The Pi verified Phase 58 DHCP cancellation and cleanup. Phase 59 adds
ARP conflict detection and activation of a wired TCP/UDP lease for the
local subnet. The Pi timed out with three completed Discover frames and
zero RX frames. Phase 60 fixes shell cleanup accounting across DHCP
teardown and adds a bounded DHCP wait with explicit active IPv4 reporting.
The Pi verified the cleanup regression. Phase 61 adds wired renewal,
rebinding, and active lease counters. The Phase 61 hardware run booted,
negotiated at 100 Mbps, reached a DHCP timeout, and released Ethernet
resources. Storage checks passed. The Windows reply from `192.0.1.1`
has no matching OurOS lease or `ethaddr ip` output in that run.
[Phase 61 capture](../proofs/pi5-wired-renewal-timeout-2026-11-27.txt)
[Secondary CPU workers](secondary-cpus.md) · [System statistics](system-stats.md) · [Process history](process-events.md) · [Process timers](user-timers.md) · [Socket readiness](socket-readiness.md)

The [Pi allocator capture](../proofs/pi5-user-allocator-2026-11-15.txt) passes
HEAPCHK and HEAPDEMO with exit 0, no remaining private pages and restored
resources. This accepts the default byte-allocation checks on real hardware.
The [status checklist](os-status.md) links the earlier protection, scheduling,
storage, shell and networking evidence.

The [UART-first platform driver plan](platform-driver-plan.md) tracks
hardware discovery, driver ownership and extra devices for physical tests.

## Process and service capacity

The kernel keeps heap-backed foreground process and supervised service lists.
Run queues and deadlines attach directly to task records. The first 512
foreground slots are looked up directly; higher slots walk the sorted list.
Batch teardown
prints the available per-task reports and keeps the first eight for later
monitor queries.
`svc stop NAME` keeps the restart configuration and stop report.
`svc forget NAME` releases a stopped service's record.

Use `proclimits` in the monitor to see the current limits. For example,
`proclimits 24 8` admits up to 24 foreground processes and 8 supervised
services for the current boot. Allocation still depends on available memory.
Stop and forget services in higher slots before lowering the service limit.
Use a limit of zero to admit tasks as backing resources allow. ASIDs can
be reassigned after a broadcast invalidation when the 8-bit tag space
fills. Process admission can exceed the number of translation tags.
`apprun -n COUNT ELF [more paths]` repeats the first ELF in a batch.

`procbudget` shows the current charge, limit, peak, and refusal count for
foreground applications and services. `procbudget FOREGROUND_PAGES
SERVICE_PAGES` sets both limits together for the current boot. A zero limit
uses the normal allocator limits. A reduction must cover the current charge.

Each live process is charged for its record, page tables and resident
mappings. Each alias of a shared or copy-on-write page counts toward its
process's budget. Demand reservations start charging pages when they become
resident. Services also retain a configuration charge while stopped or
awaiting retry. `svc forget` releases that charge. The budget describes
published process memory. Temporary ELF and page-table staging still needs
allocator headroom.

Admission and mapping changes commit only after the proposed charge fits.
An over-budget exec leaves the caller's image and descriptors usable.
Stopping and reaping a process returns its charge to the appropriate budget.

`ps` uses paged process enumeration and can display more than one page of
rows. Each page reports the state at the time of its syscall. Services
continue to see only their own row, and earlier snapshot ABIs remain
available. Existing per-parent job limits and pipeline lengths still apply.

## Core OS milestones

Phase 29 and Phase 30 completed all six original Core OS milestones.
Both QEMU profiles and the Raspberry Pi 5 acceptance runs passed.

| Milestone | Implementation and acceptance |
| --- | --- |
| Process capacity and pipelines | Phase 29 implements five foreground EL0 slots, four-stage pipelines, and a five-entry process snapshot. Pi verification passed all three pipe rings, process teardown, and recovery of page and handle resources. |
| Descriptor passing and IPC | Phase 30 adds direct parent–child mailboxes and file-rights reduction. Pi checks cover queue limits, stale peers, close-on-exec, and queued descriptor cleanup. |
| Blocking I/O | Phase 30 adds timed blocking sends and receives with backpressure, interruption, and peer shutdown. |
| Background services | Phase 30 adds one supervised EL0 service that runs alongside foreground jobs and across shell sessions. The Pi check covers restart, heartbeat progress, and explicit shutdown. |
| Signals and fault reports | Phase 30 adds parent-targeted signal delivery and structured stop records. The Pi check distinguishes signal termination, data aborts, and deadlines. |
| Larger and shared virtual memory | Phase 30 adds larger anonymous regions and explicit permission-limited child mappings, with non-executable pages and owner cleanup. |

[Phase 29 Pi capture](../proofs/pi5-pipe-chain-2026-11-24.txt) · [Phase 30 Pi capture](../proofs/pi5-core-os-2026-11-24.txt)

Phase 33 adds nested ordinary processes, descendant cleanup, and serial
terminal handoff across waiting parents. The Pi passed subtree cleanup and
redirected input. Phase 34 adds a longer terminal retest, per-child scheduler
priorities, and tick accounting. The Pi passed the priority swap and nested
terminal input. The Pi passed Phase 35's seven-stage pipeline and four-job
run and Phase 36's private file snapshots, protection, revocation, and mapped
binary transfer. The Pi passed Phase 37's named IPC, including connections
across process trees, descriptor transfer, and echo before and after a shell
exit. The Pi passed Phase 38's multi-source waits and concurrent echo
clients. The Pi passed Phase 39's service dependencies and independent
restart. The Pi passed Phase 40's inherited and irreversible limits on
four classes of process operations. Phase 41 brings up secondary CPUs
as opt-in EL1 workers. The Pi verified initial startup and fault
isolation. Firmware left a secondary pending on restart. The Pi
passed Phase 42's in-kernel worker recovery and cancellable batches.
The Pi passed Phase 43 targeted and broadcast GICv2 interrupts.
The Pi passed Phase 44's TLB invalidation and shared kernel remap
with all three workers online. The Pi passed Phase 45's shared
job queue, cancellation and remaps with parked workers. Phase 46
adds a boot-CPU broker for secondary physical memory requests.
[Process trees](process-control.md#phase-33-process-trees)
· [EL0 scheduling](process-control.md#phase-34-el0-scheduling) · [Process capacity](process-control.md#phase-35-process-capacity)
· [File mappings](user-memory.md#phase-36-file-snapshots-and-shared-views)
· [Named IPC](process-control.md#phase-37-named-ipc)
· [Event waits](process-control.md#phase-38-event-waits)
· [Named services](process-control.md#phase-39-named-services)
· [Process permissions](process-control.md#phase-40-process-permissions)
· [Secondary CPU workers](secondary-cpus.md)

## Other open work

This check uses the November 22 implementation plan, its later platform
increments, and the recorded Pi captures. The Phase 27 file-handle test
passed on Pi using RAMFS. Phase 28 passed its Pi descriptor and exec run.
[Implementation plan](implementation-plan.md) · [Pi proof index](../proofs/README.md)

### Core OS and storage

| Area | Open tasks |
| --- | --- |
| Processes and ABI | The Pi passed Phase 63 multicore EL0 batches and the opt-in multicore shell. Current QEMU runs cover ready services, per-CPU runnable queues and work stealing. [Core phase](core-vm-smp.md) |
| Memory and concurrency | The Pi passed private demand-zero pages, broadcast TLB invalidation, and two cached RP1 DMA transfers. Production DMA driver adoption is tracked in Phase 66. [Core phase](core-vm-smp.md) |
| Data and recovery | The Pi verified Phase 31 file recovery, Phase 32 v5 retention after a cold power cycle, and Phase 65 v4 archive import into v5 with staged power-cut recovery and a successful subsequent write. [Storage and apps](storage-apps.md) |
| Apps and distribution | The Pi passed the named-app lifecycle and signed multi-file installation, dependency upgrade and removal. Host and QEMU checks cover `OUROSRP2` multi-arch catalogs, `OUROSIX2` discovery, `pkgrefresh` (`/data/.pkg/catalog`), `OUROSKR1` signer rotation (`pkgrotate`, persistent `/data/.pkg/trust`), `OUROSOS1` OS bundles, spare-drive A/B + OurFS v7 installation (`osinstall`/`osupgrade`/`oscommit`/`osrollback`/`osrecover`, `/SLOTSTAT.BIN`), `chown`/sticky `/tmp` isolation, and `OSCTL.ELF` (`UOS_SYS_RELEASE`). Physical Pi validation of multi-arch discovery, rotation, and spare-drive A/B recovery remains open. [Storage and apps](storage-apps.md) |
| Networking | The Pi bound a wired DHCP lease and Windows ACKed three T1 renewals. Capture Pi renewal counters and verify rebinding, NAK and expiry on the direct cable. Add route selection across Wi-Fi and Ethernet. Test Wi-Fi DHCP broadcast rebinding, AP group-key rotation, and same-boot manual restart after cleanup. [Wired lease capture](../proofs/pi5-wired-dhcp-bound-2026-11-27.txt) |
| Platform maturity | Broaden the libc and ELF/toolchain support, process credentials and filesystem permissions, update and boot trust, CI coverage, driver soak tests, and board bring-up beyond the Pi 5 and QEMU profiles. |

### Hardware and local UI

| Plan phase | Open tasks |
| --- | --- |
| 11 and 22 · Display and media | Verify the HDMI pattern, scroll, and UART mirror once a cable is available. Extend local terminal input and rendering. Add playback and capture for a selected audio device, camera capture, DSI scanout, and GPU integration as hardware becomes available. |
| 13–14 · Bus and IRQ | Extend driver binding and clock/reset/regulator ownership. Complete RP1 endpoint MSI-X mapping and live IRQ delivery, and test DMA coherency with caches enabled. |
| 15 · Header buses | Repeat the wired GPIO loopback with the series resistor. Add GPIO edge delivery, pinmux, extra UART loopback, and device-backed I²C, SPI, PWM, and PIO tests. |
| 16 · USB | Extend the verified direct-port boot-keyboard report to shell input. Add detach/reconnect acceptance, mouse/report support, hubs, and USB3/UAS. |
| 17 · SD and Bluetooth | Extend the verified read-only microSD path with removal/reinsertion tests, full cold initialization, and write/flush checks on a spare card. Add Bluetooth HCI discovery and controller readback. |
| 19 · External PCIe | Train the link with an attached endpoint, enumerate it, allocate BARs, confirm DMA mapping, and implement NVMe discovery and read-only queues before testing writes on spare storage. |
| 20 · RTC and power | Verify battery-backed RTC retention, implement and test alarm programming and wake, and add watchdog and fan controls with ownership and thermal checks. |

The sections below retain the original milestones and detail the
subsystem foundations for those follow-up tasks.

Earlier [process control](process-control.md), [shell jobs](shell-jobs.md),
and [v4 capacity](data-v4.md) phases remain recorded in their guides.
The later process-tree, four-job and service runs above supersede the
initial single-job acceptance scope.

## Applications and multitasking

| Area | Implemented foundation | Work remaining |
| --- | --- | --- |
| Scheduling | Cooperative EL1 tasks, eight foreground EL0 slots, and three supervised service slots with startup dependencies. The Pi verified named services, pipelines, job controls, and four concurrent EL0 slices. | Local preemption timers and ordinary shell acceptance with workers online |
| Process memory | Private image, stack and heap pages, shared regions and private file snapshots, plus Pi-verified mapping controls | Broader lifecycle checks, copy-on-write and OOM policy |
| Exceptions | Contained EL0 faults and deadlines, targeted signals, and structured stop records | Debugger integration and extended signal policies |
| System calls | Checked file, terminal, process, and socket I/O, blocking IPC, local event waits, and Pi-verified inherited process permissions | Asynchronous storage and process credentials |
| Executables | Static AArch64 ELF subset and compact runtime. The current shell adds command lists and bounded text scripts. [Shell workflows](shell-workflows.md) | Pi broader exec/update validation, stored-shell persistence, larger VM and broader toolchain tests |
| Concurrency | Three secondary CPUs run EL0 slices and share the physical allocator. The Pi verified shared queues, cancellation, parked remaps, direct page allocation, secondary SPI probes and worker-local environment and heap reads. QEMU verifies recurring PL011 receive interrupts, cached boot-file reads and `fstat` on workers. [PL011 affinity](peripheral-irqs.md#pl011-receive-affinity) · [Worker-local file reads](core-vm-smp.md#worker-local-boot-file-reads) | Pi debug UART and worker-read acceptance, RP1 device IRQ ownership, driver locking and concurrent VFS, network and process mutations |

Acceptance should keep checking resource restoration, failure containment and
storage integrity while expanding the scheduler. A larger application runtime
should not assume that arbitrary EL1 driver code is already preemption-safe.

## Persistent files and installation

The writable root is volatile RAMFS and `/boot` is read-only FAT32.
`/data` supports legacy snapshots and extent-backed v5. A v4 volume stores
16 nodes and files up to 16 KiB. A v5 volume stores up to 32 nodes and
32 KiB files. Both use two checked commit banks in the separate data
partition. The Pi verified v5 retention through a clean power cycle.

| Area | Implemented foundation | Work remaining |
| --- | --- | --- |
| Writable storage | USB2 writes with checked flushes, nested directories, atomic publication and Pi-verified v4/v5 retention | Larger volumes, richer metadata, a general writable filesystem and more block-device drivers |
| Recovery | SHA-256 and two commit banks, serial export and restore, plus Pi-verified v4-to-v5 archive import and staged power-cut recovery on spare media. [Physical capture](../proofs/pi5-storage-migration-power-cut-2026-11-27.txt) | Richer repair tools and broader interruption tests |
| Local installation | Pi-verified named app staging, launch, upgrade, rollback and uninstall. [Local app lifecycle](app-lifecycle.md) | A general OS installer, partition layout planning and an end-to-end recovery workflow |
| Packages | Signed local repository, digest checks, transactional multi-file install and exact-version dependency upgrades on the Pi, plus QEMU-verified `OUROSRP2` multi-arch catalogs | Signer rotation, broader dependency resolution, and Pi validation of multi-arch catalogs |
| Downloads | Pi-verified pinned TLS and hash-checked ELF download, plus QEMU-verified `OUROSIX2` multi-arch signed catalog discovery (`pkgget discover`). [Package download](package-download.md) | Online trust policy and Pi end-to-end signed catalog discovery |

Full-image reflashing replaces `/data`; persistence refers to boots of an
installed image. New dataexport/host conversion and explicit datarestore can
carry same-format files across images. This requires a saved backup and an
empty destination; automatic preservation, merging and in-place migration remain pending.

## Local hardware and UI

The header build can start a local shell on a firmware framebuffer with
a direct USB2 boot keyboard. QEMU verified keyboard input and reconnect
alongside boot storage. Physical HDMI scanout and the integrated local
shell are ready for Pi testing. [HDMI test](hdmi-framebuffer.md)

| Layer | Next implementation and acceptance |
| --- | --- |
| Display discovery | Validate the Pi 5 firmware handoff and reserved scanout memory on hardware |
| Framebuffer console | Verify the color pattern, font, scrolling and UART mirror on HDMI |
| USB input transport | Extend host transfers/enumeration for hubs and interrupt-IN endpoints without breaking boot storage; bounded disconnect/error recovery |
| Keyboard/mouse HID | Descriptor/report parsing, boot-protocol fallback where appropriate, key/button transitions, keyboard layout and input event queue |
| Terminal/UI | Console input discipline, cursor/selection policy, text shell integration, later a window/compositor model if desired |
| GPU | Research the actual Pi 5 graphics hardware/firmware interface, command/memory validation, synchronization and display integration; framebuffer output alone does not implement this |
| Audio | Identify the chosen output path/device, then clocks, DMA, buffering and audio stream API; no universal Pi audio interface is assumed |
| General peripherals | GPIO/pinctrl, clocks/reset/power, I2C/SPI, DMA and device-specific bindings as actual use cases require |

Ethernet, USB3/UAS, SD cold initialization/write support, removable-device
handling, RTC/time, Bluetooth and other peripherals are additional driver
projects. The existing USB2 mass-storage path does not imply that arbitrary
USB classes or topologies are supported.

## Work order and evidence

The Pi passed safe reboot with file retention, two shell jobs, and bounded
command lists. The Phase 5 storage prototype passed native and emulator
tests and booted on Pi with the expected v5 mount limits. The Pi also verified
the Phase 6 app listing, the Phase 7 worker tests, background gateway pings,
three DHCP renewals, link-loss cleanup, and automatic reconnection to a
changed BSSID. A manual same-boot join after cleanup still awaits Pi
verification. The native model passes group-key rotation during a session.
Pi rotation still needs an AP that rotates keys while the Pi stays online.
[Storage prototype](data-v5.md) · [Local app lifecycle](app-lifecycle.md) · [Background Wi-Fi](background-networking.md) · [Implementation plan](implementation-plan.md)

## Extended plan

Reviewed on 2026-11-28. The original Core OS milestones, clean v5 retention,
named-app lifecycle, signed packages, and v4-to-v5 recovery on a spare
drive have Pi evidence. A four-process EL0 batch now ran concurrently on
the boot CPU and all three workers. [Four-CPU capture](../proofs/pi5-four-cpu-el0-2026-11-28.txt)

| Next phase | Deliverable | Verification |
| --- | --- | --- |
| 62 · Wired DHCP acceptance | The single-client Windows fixture is implemented and passed loopback and OurOS packet interoperability. Use the existing direct cable and Phase 61 kernel. [Fixture](socket-readiness.md#phase-62-direct-cable-dhcp-acceptance) | Match Windows replies with the Pi's lease and address. Confirm echo, renewal, rebinding, and rejection or expiry, then release the Ethernet claims and check storage. |
| 63 · Core OS foundations | Move the USB DMA workspace out of the early image and add secondary EL0 batches, demand-zero pages, broadcast TLB invalidation, and a cached RP1 DMA transfer. | Passed on the Pi, including multicore jobs, four-core remaps, two cached copies, and USB and `/data` checks after cleanup. [Core phase](core-vm-smp.md) |
| 64 · Network interfaces and routing | Add explicit interface and route selection, local and default routes, then wired gateway and DNS support. Track socket behavior when the selected path disappears. | Test an on-link peer and a routed peer. Verify link change, stale route removal, socket outcomes, and Wi-Fi coexistence on the Pi. |
| 65 · Storage acceptance and recovery | Run the v4-to-v5 archive import and staged interruption on spare media. | Passed on the Pi. The import matched the fixture, the physical cut preserved generation 4, and the next write committed generation 5. [Storage capture](../proofs/pi5-storage-migration-power-cut-2026-11-27.txt) |
| 66 · Multicore and driver integration | Normal foreground and shell sessions use the boot CPU and routed secondary workers, with ready services eligible during those rounds. IRQ affinity, broader kernel and driver concurrency, and production cache-aware DMA remain open. | QEMU passed pipelines, faults, and cleanup. The Pi recorded four simultaneous slices and released the worker resources. The ordinary shell with workers enabled still needs its Pi run. [Scheduler](core-vm-smp.md#current-scheduler) |
| 67 · Release and installer | Add an install/upgrade recovery path, repository catalog refresh and signer rotation. Extend process credentials and filesystem permissions around that workflow. | Host (`scripts/test-installer.ps1`, `scripts/test-package.ps1`) and QEMU (`scripts/test-release-qemu.py`) passed spare-drive `osinstall nvme0` with A/B boot + OurFS v7, direct spare-drive boot, `alice`/`bob` UID and sticky `/tmp` isolation, non-root `OSCTL.ELF` denials + audit logging, TLS catalog refresh (`pkgrefresh`), `K1->K2` signer rotation (`pkgrotate`) and replay/bad-signature rejections, refused upgrades, interrupted-cut recovery, trial fallback, commit, and rollback across reboots. Physical Pi acceptance pending. [Storage and apps](storage-apps.md) |
| 68 · Local input and display | Startup enables firmware HDMI scanout and USB boot-keyboard console input on a spare direct port of the USB storage controller. | QEMU passed shell typing and reconnect, framebuffer rendering, and storage regression checks. Pi acceptance requires a connected display and keyboard. [Local console](hdmi-framebuffer.md) |
| 69 · Device drivers | Continue the platform sequence with an attached peripheral. Implemented across four increments: GPIO IRQs & `/dev/gpio` (`arm,pl061` live GIC SPI 39 + RP1 bank edge reset) and RP1 `I2C`/`SPI`/`PWM` bus drivers (`drivers/gpio/`); SDHCI write (`CMD24`/`CMD25`), `CMD13` flush, removal recovery, spare-media `sdwrite`, and QEMU `sdhci-pci` + `sd-card` support (`drivers/storage/sdhci.c`, `qemu_sdhci.c`); shared `nvme_core` engine spanning QEMU ECAM/SMMU and Pi 5 external PCIe outbound/inbound windows (`pcienvme attach`/`detach`), plus runtime `watchdog` (`arm,sbsa-gwdt` live GIC SPI 42 WS0 bark and `brcm,bcm2712-pm`); and Bluetooth HCI H4 UART transport with BCM43455 reset/version/BD_ADDR and `btloop` checks (`drivers/uart/bt_hci.c`). | Host (`scripts/test-gpio-bus.ps1`, `scripts/test-sdhci.ps1`, `scripts/test-watchdog-nvme.ps1`, `scripts/test-bt-hci.ps1`) and QEMU (`scripts/test-phase69-qemu.py`) passed live PL061 GPIO IRQ, `/dev/gpio`, SBSA-GWDT bark/arm/feed/off, `sdhci-pci` write/flush/recovery, shared NVMe, H4 loopback, and resource restoration. Physical Pi 5 acceptance on attached I2C/SPI/PWM/NVMe/BT/microSD hardware remains pending. [Platform driver plan](platform-driver-plan.md) |
| 70 · Media and additional boards | Add an actual audio path, then evaluate camera and DSI/GPU work against available hardware. Implemented across full-duplex Intel HDA (`hda-duplex`: TX/RX BDL rings, `/dev/audio` read + `UOS_IOCTL_AUDIO_INFO`/`UOS_IOCTL_AUDIO_CAPTURE` ioctls, `audiotest duplex`), UAC1 descriptor validation + PCM tone/SNR stats (`drivers/audio/media_audio.c`), VirtIO GPU 2D display (`drivers/display/virtio_gpu.c`: `GET_DISPLAY_INFO`, `RESOURCE_CREATE_2D`, `RESOURCE_ATTACH_BACKING`, `TRANSFER_TO_HOST_2D`, `SET_SCANOUT`, `RESOURCE_FLUSH`, `gputest`), camera YUYV/RGB888->XRGB8888 pipeline & Pi 5 CSI/ISP/DSI/V3D/I2S DT evaluation (`drivers/display/media_frame.c`, `mediacheck`), and the `rpi_zero2w` board target (`boards/rpi_zero2w/`, `bcm2836_irq.c`, `bcm283x_sd.c`, `MMU_BCM283X`). | Host (`scripts/test-media-phase70.ps1`) and QEMU (`scripts/test-phase70-qemu.py`) passed live `hda-duplex` playback/capture, `/dev/audio`, VirtIO GPU 2D scanout, `mediacheck`, and `qemu-system-aarch64 -M raspi3b` boot with EL1 write-back MMU, heap, 100 Hz BCM2836 local timer IRQs, and Arasan SDHCI FAT32 `/boot` mount/read. Physical Pi 5 CSI/DSI/V3D/I2S and physical Pi Zero 2 W hardware acceptance remain pending. |

Storage and peripheral acceptance can proceed while the network and
scheduler tracks advance. Each increment records the command output,
native or emulator checks where applicable, and the Pi result for its
hardware-facing behavior.

## Review increment (2026-11-28, evening)

This increment covers the items from the whole-project review. Native and
QEMU suites pass for each item. Each still needs the Pi checks in the linked
guide before it counts as hardware-accepted.

| Item | Implemented | Pi acceptance |
| --- | --- | --- |
| Default caches | No `ouros.cache=` argument now selects `wb-user`: write-back kernel text, heap and EL0 memory with I/D caches on. `ouros.cache=nc`, an unknown value or a duplicate key selects the uncached profile, and `image-rpi5.ps1 -Uncached` builds such an image. [Cache profiles](cache-profile.md) | Boot a boot-file update without a cache argument and repeat the `wb-user` capture, plus physical `/data` writes and Ethernet/Wi-Fi traffic. |
| Real atomics | Under write-back profiles, the shared PMM lock uses `LDAXR`/`STXR` on a write-back heap word. The bakery lock remains for `nc` and the SMP work queue. [Exclusive-monitor lock](core-vm-smp.md#exclusive-monitor-pmm-lock) | `smpstart` must print the exclusive-monitor line, then repeat `smpmem 16` and `smpmeminfo`. |
| FP/SIMD | Lazy first use with zeroed state, boot-CPU ownership tracking and per-slice save and restore on every CPU. `uos_system_stats` reports FP/SIMD, AES and SHA-256 support. [FP/SIMD and libc](fpsimd-libc.md) | `FPCHK.ELF` alone, three on the boot CPU, and four under `appmulti`. |
| User runtime | A C library subset for segmented applications (`LIBCCHK.ELF`). | `run /boot/LIBCCHK.ELF` |
| Networking | TCP listen/accept (syscalls 102–103), a 4 KiB sliding send window with go-back-N, and DHCP-provided default routes for TCP and UDP. `TCPSRV.ELF` is a one-client echo server. [TCP sockets](tcp-sockets.md#server-sockets-send-window-and-default-route) | On-link server passed on the Pi: a Windows client over the direct cable, two back-to-back servers on one port, with clean claims and storage afterward. [TCP server capture](../proofs/pi5-tcp-server-2026-11-29.txt) The routed peer through a real router is still open. |
| Kernel concurrency | Workers also serve `ARG` and `GETCWD`, using `AT S1E0W` to check destination pages. [Worker-local syscalls](core-vm-smp.md#worker-local-arg-and-getcwd) | `appmulti` with `EXECCHK.ELF` and `worker_svc_mask` containing `0x10`. |
| Storage | Eight RAM pages cache ordinary `/boot` and `/data` v5 reads. Write verification reaches the media. A larger extent format remains open. [Block read cache](storage.md#boot-sector-cache) | `storageinfo` shows occupied cache pages and hits after repeated reads. |
| Tooling | Incremental kernel builds (`build.ps1 -Rebuild` forces all), one host-test runner (`test-host.ps1`) in CI, the three orphaned host tests wired in, and the RAMFS test link fixed. | None |

## Core OS expansion sequence

### Six upgrade tracks

The six-track proposal can be delivered incrementally. Previous Pi
benchmarks measured individual workloads. Establish a workload baseline
before claiming a system-wide gain.

| Track | Current baseline and implementation order |
| --- | --- |
| 1. Speed | Aligned word copy/fill, 8-bit ASIDs and write-back EL0 memory are Pi-verified. Measure workload performance across cache profiles and use contention measurements to guide kernel concurrency. [Cache modes](cache-profile.md#el0-cache) |
| 2. Memory | Demand-zero reservations are Pi-verified. Guarded stack growth extends the existing stack from 16 KiB to 32 KiB on demand. The current user arena shares one leaf table, so defer higher-level allocation until the arena expands. Add page reference counts before copy-on-write. [Stack growth](user-memory.md#guarded-stack-growth) |
| 3. Applications | The Pi passed segmented ELF loading, globals, BSS and permission checks twice. Numbered descriptors cover files, terminal streams, pipeline endpoints, TCP, UDP and timers. Channel integration remains open alongside broader libc and process storage. [ELFCHK capture](../proofs/pi5-segmented-elf-2026-11-28.txt) · [Numbered descriptors](file-handles.md#numbered-descriptors) |
| 4. Terminal | Build a RAM cell buffer and dirty redraw first, then add ANSI handling and input queues. Add editing and completion before job suspension. |
| 5. Storage | Specify flush and write ordering in a shared block cache. Keep v5 readable while developing larger extents and spare-media recovery. Test each microSD or NVMe transport with attached hardware. |
| 6. Timers | Worker-local timers, boot-CPU idle deadlines and user timer event waits have physical evidence. Extend the deadline machinery to runnable workloads, measure delivery latency, and handle RTC alarms and fan control as platform work. |

### Implementation increments

The scheduler switches tagged EL0 roots without a full local stage-1
invalidation. Workloads can opt in to write-back EL0 pages. The build now
exercises separate RX, RO and RW segments and BSS zeroing with ELFCHK while
retaining the compact single-segment profile for existing apps.
Timer readiness already reaches the event wait API through the scheduler's
checks. Keep these working interfaces and measure gains on specific Pi
workloads and hardware configurations.

| Order | Work | Acceptance |
| --- | --- | --- |
| 1. Memory routines and baseline | Shared integer-only copy and fill between the kernel and EL0, with aligned 64-bit transfers and byte fallbacks. | Native guard tests and QEMU passed. Three Pi runs measured about 4.0× faster aligned copy and 15.6× faster aligned fill for this benchmark. [Pi capture](../proofs/pi5-memory-benchmark-dtb-2026-11-28.txt) |
| 2. Tagged address spaces | 8-bit ASIDs, reserved kernel tag, distinct staged exec tag, scoped mapping and retirement invalidation, and full invalidation for global-map tests. [MMU implementation](core-vm-smp.md#mapping-updates-and-tlb-invalidation) | QEMU passed isolation, exec, permission changes and service teardown. The Pi retired all 15 tags and measured 2.27× faster synthetic switches in `asidbench`. [Pi capture](../proofs/pi5-asids-2026-11-28.txt) |
| 3. Cacheable RAM and DMA | The EL0 arena, now the default `wb-user` profile, gives kernel and user aliases matching WB attributes and adds executable-page cleaning before instruction invalidation. [Cache profile](cache-profile.md#el0-cache) | Pi 5 verified USB boot, demand paging, shared memory, cached RP1 DMA and v5 bank validation under `wb-user`. All 1,024 EL0 pages were reclaimed. Workload measurements are pending. [Pi capture](../proofs/pi5-cached-user-2026-11-28.txt) |
| 4. Timers and kernel concurrency | Worker EL0 slices use local one-shot preemption. The boot CPU selects the earliest live deadline while idle. Workers allocate pages through the shared PMM lock and serve four scalar syscalls from per-slice state. Extend kernel ownership to selected process mutations in a later increment. Test RTC alarms and fan control in separate platform increments. [Local syscalls](core-vm-smp.md#local-scalar-syscalls) | The Pi passed both timer stages and 16 direct allocation rounds on all four CPUs. The mixed `appmulti -t 10` run passed exec, process permissions and timers, recorded all four worker syscall types, and restored resources. [Pi capture](../proofs/pi5-cached-user-2026-11-28.txt) |
| 5. VM and applications | ELFCHK covers segmented images. STACKCHK covers zero-filled guard-bounded growth, syscall buffers and exec reset. Add reference counts before copy-on-write and allocate table levels on demand when expanding beyond the current leaf. Introduce unified file descriptors with compatibility wrappers, then grow process capacity and the userspace libc subset. [Stack growth](user-memory.md#guarded-stack-growth) | The Pi passed legacy and segmented apps, including spawn/exec isolation and permissions. Physical stack growth acceptance is pending. Verify copy-on-write under memory pressure and stress descriptor lifetime and large process trees. [ELFCHK capture](../proofs/pi5-segmented-elf-2026-11-28.txt) |
| 6. Terminal | Store screen cells in RAM and render dirty cells to HDMI. Introduce a bounded ANSI parser and then cursor editing, recall and completion. Add input rings with independent UART and USB producer ownership. Extend canonical and raw modes and add Ctrl+Z after process suspension is verified. | Verify old serial sessions, HDMI scroll/rendering, input bursts, reconnect, line editing and escape parser bounds. Confirm both UART and local use on the Pi. |
| 7. Storage | Add a reusable block cache with explicit flush semantics. Prototype a larger extent-backed format alongside v5 on spare media, with migration and recovery. Test microSD writes on a supported spare card. Develop NVMe after external PCIe enumeration and DMA are stable and an adapter is available. | Exercise large files, full disks, write ordering, interrupted flushes and recovery. Retain a v5 read/import path and measure verified throughput on each transport. |

The Pi verified relocation from the legacy firmware DTB address
`0x200000` to `0x02000000` during kernel startup. Direct firmware loading
into the new window remains a full-image test. The same serial run reported
no enabled framebuffer and keyboard console off. Wired DHCP rebinding and
route selection remain in the networking track. [Memory and DTB capture](../proofs/pi5-memory-benchmark-dtb-2026-11-28.txt)
[Arm memory management](https://developer.arm.com/documentation/101811/latest/) ·
[Arm Generic Timer](https://developer.arm.com/documentation/102379/latest/) ·
[AArch64 ELF ABI](https://github.com/ARM-software/abi-aa/blob/main/aaelf64/aaelf64.rst)

### Memory benchmark

Run `membench` at the Pi monitor. It compares byte and word paths over
128 passes of one 4 KiB page per case. It reports the architectural counter
frequency and elapsed ticks, checks the results, then frees both scratch
pages. Repeat on the same boot configuration before comparing results.
QEMU checks verify correctness and cleanup. Use physical counter readings
for speed claims.

## Next-level implementation plan

Reviewed on 2026-11-29 at `9727e77`. This sequence extends the six upgrade
tracks above. It starts with measured baselines and terminal improvements,
then delivers storage and runtime work in independent increments.

### Starting point

- The Pi passed two TCP echo sessions on port 7000. The latest commit records
  that reuse test. Passive-open validation before slot allocation and cleanup
  after peer-first close remain open. The retest showed two occupied
  `TIME_WAIT` slots. Off-subnet TCP and UDP still need a Pi run through a
  DHCP-provided router. [Pi TCP retest](../proofs/pi5-tcp-server-2026-11-29.txt)
- The Pi passed FP/SIMD switching across explicit yields, libc smoke tests,
  direct SMP page allocation with the exclusive-monitor lock, and six
  worker-local syscall paths. A forced FP timer preemption test, verified
  migration of the same live FP context, and a Pi boot with the cache argument
  omitted remain acceptance work. [SMP implementation](core-vm-smp.md)
- OurOS already supports demand-zero mappings, guarded stack growth, read-only
  file snapshots, memory-pressure reports, and idle one-shot wakeups.
  The shell already supports redirection, command lists, variables, `$?`,
  history replay, and sourced scripts. Build on those interfaces.
  [User memory](user-memory.md) · [Shell workflows](shell-workflows.md)
- V5 already has directories, rename, two metadata banks, and write readback.
  Its data pool uses bounded contiguous file extents. The existing 64-sector
  cache serves `/boot` reads. The next storage step is a scalable allocation
  and commit model. [V5 layout](data-v5.md) · [Boot cache](storage.md#boot-sector-cache)

### Delivery order

| Milestone | Implementation | Acceptance |
| --- | --- | --- |
| 1. Reliability and measurement | Close the TCP receive validation and peer-first close findings, and wire the TCP and file/cache regressions into CI. Settle libc numeric edge cases and add direct FP preemption and migration checks. Add boot-stage timestamps from the architectural counter. Add a monitor profiler that reports per-process user/kernel time and timed syscall aggregates, then add cycles and retired instructions where the PMU is available. | Measure repeated boots, ELF launches, pipelines, USB reads and Ethernet on the same Pi. Show that profiling distinguishes unsupported PMU events from a zero count, and preserves the existing boot and scheduling behavior. Record the actual FP preemptions and CPU transitions. |
| 2. Interactive shell | Extend the line editor with left/right, Home/End, history navigation and Ctrl+A/E/K/U/W. Add tab completion for commands and paths, shared user-facing error strings, and a hint for known monitor commands. Add an explicit foreground timeout such as `run -t 120`, with a matching kernel budget contract and existing defaults preserved. | Check serial input splits, bounded paste, quoting, long lines, completion under both mounts, cancellation, and clean timeout/reap. Check v4 shell size compatibility. Repeat input and history checks with a USB keyboard when available. |
| 3. Storage v6 and recovery | Specify redundant commit anchors, a variable inode table, bitmap allocation, multi-extent files, and the usable capacity bounds. Build host image, import and read-only checker tools first. Use a bounded metadata journal with staged data extents, flush ordering, checksummed commit records and verified replay. Land directory growth, rename, hard links and timestamps incrementally. Add explicit repair after the read-only checker. | Keep v5 mounted and importable. Verify larger files and directories, full/fragmented volumes, corrupt metadata, failed writes/flushes and interruption at every commit stage. Compare file and tree hashes after spare-media migration and Pi power cuts. |
| 4. Runtime and usable applications | Extend libc with descriptor-backed `FILE` I/O, per-thread-ready `errno`, `strtod`, time conversion, `getopt` and event-wait-backed `poll`/`select`. Reuse existing `qsort` and allocator. Start with Lua as a static port. Add a small editor after terminal raw mode, and a bounded HTTP client and read-only server after TCP connection lifecycle tests pass. | Run upstream Lua tests applicable to the supported platform, test stdio buffering and errors, and compare the HTTP response bytes with known files over the direct cable. Verify socket cleanup and sequential connections beyond the current connection-slot limit. |
| 5. Data-path performance | Add bounded USB multi-sector BOT reads and sequential `/boot` read-ahead. Compare per-target `-O2`, then optional LTO, against the current build. Benchmark integer pair-load/store copy routines first. Gate EL0 NEON and accelerated SHA-256/AES on capability checks and retain portable paths. Trial cache-maintained DMA on one payload path at a time, with explicit ownership and the NC path as a fallback. Use boot timings to tune the USB wait. | Compare median and tail times, CPU cost and bytes per second on the Pi. Verify hashes, partial transfers, unaligned/tail bytes, ring wrap, disconnect, and DMA quiescence before release. Require measurable gains for default changes. |
| 6. Kernel scaling | Workers serve `/boot` cache hits and ready pipe transfers. The scheduler has deadline queues, per-CPU runnable FIFOs and work stealing. Foreground tasks and services have independent page budgets with the existing snapshot ABIs. QEMU xHCI probes cover INTx and MSI-X acknowledgment, diagnostic ring wrap and worker completions for a read-only USB storage check. Host models cover temporary RP1 bus numbering, MSI doorbell mapping and masked GEM vector programming with rollback. | Verify RP1 bus numbering and the masked vector probe on the Pi. Exercise live MSI-X through BCM2712 MIP and GEM acknowledgments before transferring live device queues. Stress slot exhaustion and interrupt routing under load, and compare tick latency with and without affinity. [Scheduler](core-vm-smp.md#current-scheduler) · [Peripheral IRQs](peripheral-irqs.md) |
| 7. Deadlines and clocks | Extend one-shot scheduling to runnable workloads. Use a bounded deadline queue and convert the existing sleep, event and network timeout paths incrementally. Add monotonic and realtime clock interfaces, preserve monotonic deadlines across wall-clock changes, and sync from RTC or NTP. Expose user and kernel CPU time in `ps` and add a separate CPU-time budget. Verify RTC alarm programming and wake. | Measure wakeup latency and idle interrupt counts. Exercise cancellation, periodic overruns, TCP/TLS timeout regressions and time jumps. Keep untrusted network time out of security-sensitive certificate decisions until validated by the trust policy. Verify alarm wake on the Pi. |
| 8. Address-space and process model | Add page reference counts and immutable shared ELF text first. Expand to sparse page tables with per-process stack, heap and mapping quotas. Add fault-backed read-only `/boot` mappings, then evaluate copy-on-write for private pages against cheaper spawn. Add slab caches where measurements show benefit, richer `vmstat` counters, and a deterministic OOM policy after accounting is reliable. Grow toward shared-address-space threads, futex-style waits, signal handlers, SIGCHLD/SIGALRM and job suspension. | Verify permission and cache-alias consistency, final reference release, simultaneous write faults, TLB shootdown, and failure recovery under pressure. Stress thread teardown and signal delivery before adding Ctrl+Z. |
| 9. Local console and developer tools | Add raw input through explicit terminal ownership, bounded ANSI handling, HDMI dirty redraw, scrollback, colour and a status line. Add `top`, a pager, simple `if` and `for` in sourced scripts, and optional prompt status. For diagnostics, add bounded panic register/backtrace output and process identity, an opt-in runtime watchdog, a serial GDB stub, syscall tracing and controlled core dumps. | Verify UART and HDMI/USB sessions, raw-mode restoration, reconnect and invalid escape handling. Exercise reset on a spare system. Persist a bounded panic record on a safe boot path after a warm reset if a suitable handoff region exists. Verify that faults in storage or locks leave serial reporting and recovery available. |
| 10. Credentials, deployment and more media | Add process UID/GID inheritance and VFS checks before exposing privileged monitor actions or general installation. Carry owner/mode metadata into v6. Build signed catalog refresh, signer rotation and recoverable upgrades. Evaluate a shared runtime before dynamic linking. After v6 recovery is proven, add write-back with explicit flush, SD writes and NVMe as separate transport milestones. Use a dedicated writable FAT32 exchange volume if Windows interoperability is needed. | Test access checks, invalid signatures, interrupted installs and rollback on spare media. Verify transports independently with readback and power cuts before enabling writes in everyday use. |

The extent image format now has a Windows host reader and writer. Tests
cover legacy backup import, extent reads beyond the 2 GiB boundary, multi-extent
files, and recovery from corrupt commit records, allocation maps and payloads.
The kernel mounts the same format read-only by default and exposes recovery
diagnostics through `datacheck`. The opt-in writer publishes copy-on-write
updates through the checkpoint ring. Native interruption tests and QEMU
exercise recovery, read-only enforcement, and interoperability with the
host tooling. The Pi image builder can create a spare recovery image
seeded from a v4 archive. Physical v6 recovery testing remains open.
The transaction cache queues four dirty pages and batches adjacent
sectors across page boundaries. Opt-in v6 file write-back holds up to
four pending files in PMM memory and flushes them through the existing
checkpoint barriers. [Pi v6 spare-media acceptance](storage-apps.md#pi-v6-spare-media-acceptance) ·
[Deferred v6 file writes](storage-apps.md#deferred-v6-file-writes)

### Engineering constraints

- A larger `/data` volume increases capacity. Windows file exchange needs
  a supported exchange format or an import/export tool. Keep the firmware
  boot volume read-only during normal OurOS use.
- Early v6 commits should publish payload data before metadata references it.
  Recovery tests must cover journal wrap, failed readback, and preservation of
  the last committed state. Compare commit ordering against a documented
  journal design. [Journal commit reference](https://docs.kernel.org/filesystems/ext4/journal.html)
- Keep kernel FP/SIMD ownership isolated while evaluating accelerated copy.
  PMU profiling must detect availability per CPU and handle counters that
  wrap. Extend the existing architectural timer path for deadlines.
  [Arm PMU reference](https://developer.arm.com/community/arm-community-blogs/b/tools-software-ides-blog/posts/profile-firmware-with-performance-monitor-unit-in-armv8-a-cpu) · [Arm Generic Timer guide](https://developer.arm.com/documentation/102379/latest/)
- Keep collection on the panic path bounded and independent of filesystem
  locks. Feed the runtime watchdog from verified kernel progress. Keep
  hardware alarm and watchdog tests independent of ordinary boots.
  [Raspberry Pi runtime watchdog](https://www.raspberrypi.com/documentation/computers/config_txt.html#kernel_watchdog_timeout)

### Reliability and boot timing

The Pi passed the libc, clock and timeout tests, both DMA modes, storage
bank checks and worker-side environment queries after the shell/runtime
update. On the SanDisk stick, a single 512-sector measurement took about
256 ms for individual reads and 98 ms for batched reads. The hashes
matched. This capture contains no physical keyboard editing check.

The following increment adds active one-shot process deadlines on the
boot CPU, line-at-a-time output from `ENV.ELF`, and an opt-in boot updater
transition from the legacy 2 MiB DTB placement to 32 MiB. It backs up the
original profile and kernel together. The Pi booted with the relocated DTB
and delivered all eight active wake interrupts before the next periodic tick.
The longest of eight 1.5 ms sleeps was 1,522 µs. Both v5 generations remained
valid and the four environment processes printed complete lines.

The Pi passed immutable `/boot` ELF sharing and copy-on-write for writable ELF
pages. The final COW service stop left zero template pages and both v5 banks
valid. The Pi also passed read-only demand-paged `/boot` mappings with
identical eager and lazy hashes and zero open files after exit.
Fork adds copy-on-write for private heap and stack pages.
Demand-loading ELF program segments and inheriting explicit VM regions
across fork remain open.
[ELF page sharing and copy-on-write](core-vm-smp.md#immutable-elf-page-sharing)
[Process fork](core-vm-smp.md#process-fork)
[Demand-paged boot file mappings](user-memory.md#demand-paged-boot-file-mappings)

The terminal tools add timed and nonblocking key reads, shared UART and
USB navigation key codes, framebuffer geometry, screen clearing, a pager,
and an editor. Physical checks cover UART input and the HDMI/USB console.
[Terminal tools](shell-workflows.md#terminal-tools)

The first batch validates TCP peer ports before reserving a listener's
connection slots. A peer-first close releases its slot after the final
acknowledgment and handle close. The TCP model runs six sequential echo
sessions on one port, and CI runs that model and the file/cache regression.
[TCP server and close handling](tcp-sockets.md#server-sockets-send-window-and-default-route)

Use `bootstats` at the monitor to read the original startup timestamps.
Add `ouros.bootstats=on` once to the Pi's existing `CMDLINE.TXT` line to
also print them before the automatic shell or on a mount failure. The
counter starts at C kernel entry and excludes firmware time. Each row
reports cumulative ticks, ticks since the previous checkpoint, and stage
status. Convert ticks to seconds with the report's `counter_hz` value. The
`shell-launch` checkpoint marks entry into the shell launch path, before
ELF loading. Serial output between checkpoints counts toward elapsed time.

Pi acceptance for this batch covers the timestamp report, six consecutive
direct-cable echo sessions with slot release, and storage and resource
checks after shutdown. PMU accounting and boot-path optimization follow.
