# OurOS hardware portability roadmap for tasks 311–370

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

OurOS should boot, install, update, and run a useful workload across a growing set of PCs, single-board computers, and virtual machines. Hardware support is measured per platform profile. A profile names the CPU architecture, board or machine family, firmware, boot medium, and required devices. An x86_64 desktop result and a headless RV64 result can both pass with different requirements.

Start with the existing AArch64, RV64, and x86_64 QEMU targets and the Raspberry Pi 5. Expand to a physical x86_64 UEFI PC, a second supported AArch64 board, and an RV64 board with documented firmware and available hardware. A physical Pi Zero 2 W remains a separate low-memory bring-up target. Add more architectures through the same porting process once the reference profiles hold steady.

This roadmap follows [tasks 261–310](next-50-tasks-261-310.md). Carry their outstanding hardware and release qualification forward through the [preview handoff](../preview-handoff.md). The tasks below extend those capabilities to additional platforms and add the interfaces needed to support them.

## 311–315 · Platform support and porting foundations

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 311 | Define a versioned hardware support profile and validation schema. | Record firmware, CPU features, minimum RAM, boot media, device IDs, essential capabilities, known gaps, and evidence links. Validate profiles for the current three QEMU targets and Pi 5. Reject missing requirements and evidence for the wrong revision. |
| 312 | Normalize architecture and firmware boot handoffs. | Publish a common boot context for memory, reserved regions, consoles, boot media, and firmware tables. Existing boot paths consume it and reject overlapping or out-of-bounds fixtures. |
| 313 | Isolate architecture operations for timers, interrupts, MMU, SMP, and shutdown. | Run a shared conformance fixture for monotonic time, timer interrupts, page permissions, interprocessor signaling, and shutdown on all three QEMU architectures. |
| 314 | Add a board-port scaffold and early bring-up self-test. | A contributor can generate a minimal board profile, add firmware data, and run an early console, allocator, timer, and interrupt test. Exercise the scaffold on a disposable emulator profile. |
| 315 | Generate a boot-time hardware inventory and driver-match report. | Export device IDs, buses, driver bindings, unsupported devices, and boot decisions in a stable format. Show a device on the supported path and a device left safely unbound. |

### Local verification

- **311** The four reference profiles validated. Regression tests rejected missing checks, duplicate device identities, and evidence from a different revision or source snapshot.
- **312** AArch64 QEMU and RV64 used the validated FDT context. x86_64 booted through Multiboot1 and UEFI with verified allocator bounds. Host tests rejected overlapping RAM, reserved arena collisions, and overflowing ranges. The updated Multiboot2 adapter still needs a dedicated GRUB replay.
- **313–315** The shared QEMU fixture passed on AArch64, RV64, and x86_64 using generated board scaffolds. All three passed timer IRQ, permission, interprocessor signaling, and shutdown checks. Each reported a bound VirtIO block device and at least one unbound device.
- The Pi 5 header kernel built successfully. Exact-revision physical evidence remains pending. Hosted CI will run the shared fixture and upload its UART and JSON reports.

See [platform porting and evidence](../platform-porting.md) for commands and record formats. The local QEMU reports are under `build/phase311-315-platform-final/`.

## 316–320 · Firmware and first physical ports

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 316 | Add a portable UEFI boot application for x86_64 and AArch64. | Boot both architectures in QEMU through EFI removable-media paths, preserve the firmware memory map and boot device, and print actionable serial diagnostics when handoff fails. |
| 317 | Discover essential PC devices from ACPI and UEFI. | Derive CPU topology, interrupt controllers, PCI roots, and available serial or power interfaces from validated tables on two distinct firmware fixtures. |
| 318 | Bring up a physical x86_64 UEFI reference PC. | Capture cold boot from removable media, timer and multicore operation, EL0 shell, input, and clean shutdown. Record exact firmware, controller IDs, and limitations. |
| 319 | Port OurOS to a documented non-Pi AArch64 reference board. | Use firmware-provided device data to boot to an EL0 shell with a mounted root, working timer, and at least one verified network or storage path. |
| 320 | Bring up a physical RV64 reference board through SBI or UEFI. | Boot to the shell, start additional harts when available, mount supported media, and verify process execution and clean reboot with captured firmware and board identifiers. |

### Implementation and verification

- **316** Both removable-media EFI paths booted in QEMU and reported the final map and boot-device path. The AArch64 fixture mounted a read-only VirtIO volume, ran an EL0 program and shut down through PSCI. A second boot verified the missing-RSDP diagnostic.
- **317** The x86_64 kernel consumed MADT CPU IDs and the COM1 I/O APIC route on i440FX and Q35. Both reported FADT power information, and Q35 reported its MCFG window. Two host fixtures covered legacy and newer ACPI tables, including x2APIC inventory, multiple ECAM segments, SPCR and malformed records.
- **318** Physical x86_64 acceptance and native root-storage and shutdown support remain pending.
- **319** The ROCKPro64 is the proposed non-Pi AArch64 reference board. Its board-specific port and physical acceptance remain pending.
- **320** VisionFive 2 is the proposed RV64 reference board. Its board-specific port and physical acceptance remain pending.

See [EFI verification and physical reference ports](../firmware-reference-ports.md) for build paths, fixture commands and capture requirements.

## 321–325 · Driver and bus infrastructure

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 321 | Add a device binding lifecycle with ordered dependencies and hotplug. | Attach, quiesce, detach, and reattach a device while coordinating clocks, resets, IRQs, and DMA. Verify failed probe and surprise removal release every acquired resource. |
| 322 | Generalize PCI and PCIe enumeration across firmware and host bridges. | Enumerate multiple segments, bridges, and 64-bit BARs. Exercise legacy interrupts and MSI/MSI-X, and verify a failed resource assignment leaves neighboring devices operational. |
| 323 | Standardize DMA mapping for coherent and non-coherent devices. | Verify scatter-gather transfers with address-width limits, alignment constraints, and bounce buffers. Keep physical addresses within the device's mapped ranges through teardown. |
| 324 | Add platform IOMMU domain management for supported controllers. | Assign and revoke a device's DMA mappings without disturbing another device. Check fault reporting and cleanup in an IOMMU-capable virtual profile, and publish fallback policy by platform. |
| 325 | Extend USB host support to mixed-speed devices and hub hierarchies. | Enumerate composite USB devices, keyboards, pointer devices, and storage through a powered hub. Verify disconnect during I/O, reconnect, and continued service for the other devices. |

### Implementation and verification

- **321** The NVMe lifecycle reverses partial attachments and retains prerequisites when quiescence fails. The native fixture exercises failed probes and surprise cleanup. QEMU exercises detach and reattach with a second controller active.
- **322** Firmware ECAM discovery tracks separate PCI segments. The native fixture verifies segment traversal and bridge rollback. QEMU verifies nested bridges, 64-bit BAR handling, INTx, MSI and MSI-X.
- **323–324** The host test verifies scatter-gather limits, bounce and cache synchronization. The ARM QEMU fixture verifies requester-specific SMMUv3 fault handling, revoke, reattach and peer I/O continuity.
- **325** QEMU verifies two USB2 hub tiers, keyboard reattach during read-only storage traffic, and pointer continuity. Composite descriptors are covered by host tests. Physical powered hubs and storage-device rebind remain pending.

See [driver and bus infrastructure](../driver-bus-infrastructure.md) for the support boundaries and verification commands.

## 326–330 · Storage and removable media

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 326 | Add AHCI SATA storage for UEFI PC profiles. | Discover a supported disk, perform bounded DMA and cache flushes, handle a timeout or reset, and reopen an OurFS volume in QEMU and on one reference PC. |
| 327 | Extend NVMe namespace support for PC and ARM storage. | Identify supported namespaces and logical sector sizes, exercise queue reset and flush, and verify durability through reboot. Keep the installer tied to the selected namespace identity. |
| 328 | Add GPT parsing and stable partition identifiers end to end. | Find the intended root by UUID on GPT and existing MBR layouts. Test CRC failures, overlapping entries, backup-header recovery, and disk reordering with two same-sized devices. |
| 329 | Support read-only interoperability with exFAT and ext4 volumes. | Mount representative supported-format images and match directory listings and file hashes against a host reference. Refuse unsupported filesystem features and verify media bytes stay unchanged. |
| 330 | Unify removable-media mount, eject, and I/O failure handling. | Use a common lifecycle for supported USB, SD, and other removable devices. Check busy eject, synchronized removal, surprise removal, clean remount, and survival of an unrelated mounted volume. |

### Implementation and verification

- **326** The x86_64 UEFI AHCI driver reopened a written OurFS v7 volume across QEMU boots. Physical PC verification remains pending.
- **327** The NVMe core identifies a selected namespace and revalidates its identity after queue recovery. The host fixture covers 512-byte and 4 KiB logical sectors. The x86_64 and AArch64 paths share that core.
- **328** Native tests cover GPT CRCs, backup recovery, overlap rejection, and reorder-safe IDs on same-sized disks. AArch64 QEMU mounted FAT32 using an explicit GPT PARTUUID.
- **329** QEMU mounted read-only ext4 and exFAT fixtures and read the expected directory entries and file bytes while preserving their source images.
- **330** The secondary USB and NVMe paths share mount and eject rules. QEMU verified busy eject, confirmed USB removal, remount, and continued access to the primary volume. Physical SD hot-remount remains pending.

See [storage portability](../storage-portability.md) for commands and per-platform limits.

## 331–335 · Memory, CPU, and process scalability

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 331 | Add memory zones and reservation accounting for low-memory and large-memory machines. | Run allocation and reclaim at a documented memory floor and on a machine with RAM above 4 GiB. Preserve firmware-reserved ranges and DMA address constraints under pressure. |
| 332 | Make the timer and scheduler topology-aware. | Handle varying CPU counts and heterogeneous core discovery. Verify affinity, migration, wakeups, and CPU offlining where supported, and publish latency and throughput for the tested topology. |
| 333 | Unify system-wide resource accounting and enforce per-service limits. | Limit CPU, memory, processes, and open descriptors for one service group. Verify bounded failure and continued operation of a separate group, then recover the resources at exit. |
| 334 | Implement a portable userspace fault and core-dump ABI. | Generate inspectable crash reports from the three architectures with correct register state, fault address, and module build IDs. Verify policy controls dump access and private memory exposure. |
| 335 | Qualify common file-backed mapping and synchronization behavior. | Run the same shared mapping, flush, futex, and process-exit suite on AArch64, RV64, and x86_64. Declare capability gaps explicitly and require the agreed base behavior in the target matrix. |

The Windows QEMU storage group runs `scripts/test-runtime-portability.py` and publishes per-target UART logs.

- **331** `memzones` reports physical RAM, reserved and managed pages, free pages, and pages cached in per-CPU magazines. DMA32 is below 4 GiB. The high zone spans the remaining addresses supported by the allocator. The QEMU matrix covers 48 MiB, 256 MiB, and 5 GiB and checks aligned allocation and release in each populated zone. Physical pressure and reclaim qualification is pending.
- **332** AArch64 `cpulist` reports firmware CPU IDs and any advertised frequency and capacity. RV64 uses the device tree's timebase when it is representable in the current timer conversions. The AArch64 test covers one, two, and four CPUs and secondary CPU start, interrupt routing, and stop. Capacity-aware placement, mixed-core measurements, and cross-port affinity and migration qualification remain open.
- **333** On AArch64, `svc start -n NAME -L PAGES FDS CPU_MS PERIOD_MS PATH` adds a page charge ceiling, a combined file and numbered descriptor budget, and periodic CPU throttling. Services run one process. `svc status NAME` reports configured limits, charged pages, open descriptors, and live CPU usage. Legacy transport handles and system-wide accounting across architectures are pending.
- **334** A parent can call `uos_child_core` before reaping a faulted child. The record contains general registers, instruction and stack pointers, fault status and address where available, and the main executable's SHA-256. The QEMU check compares the digest with the disk fixture and exercises access before and after reaping. Linked-module build IDs and portable persistent core files remain open.
- **335** All three targets exercise a private read-only file mapping, `msync`, PI futex lock/unlock, and process cleanup. RV64 and x86_64 currently map file snapshots of up to 64 KiB and check shared anonymous mappings across fork. AArch64's writable shared file mappings use its existing writeback tests. Writable shared file mappings and durable `msync` on RV64 and x86_64 remain open.

## 336–340 · Networking across platforms

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 336 | Add a PCIe Ethernet driver for one controller available on the reference PC. | Verify IPv4 and IPv6 configuration, TCP/UDP throughput, link changes, and bounded TX/RX resource use on the corresponding virtual device and a physical adapter. |
| 337 | Add class-based USB Ethernet support. | Validate one CDC Ethernet class adapter with cold plug, hotplug, DHCP, sustained transfers, and recovery after detach while onboard networking stays usable. |
| 338 | Generalize Wi-Fi configuration across hardware drivers. | Exercise one additional supported Wi-Fi adapter through a shared scan, join, diagnostics, and reconnect interface. Preserve existing Pi behavior and keep credentials out of captures. |
| 339 | Add portable network policy for multiple NICs and isolated services. | Demonstrate per-interface DNS, IPv4/IPv6 route changes, and default-deny service ingress with two NICs. Verify policy persists across clean reboot. |
| 340 | Add network time synchronization and boot clock policy. | Test an RTC-equipped and RTC-less profile against a controlled reference. Handle unavailable time and backward wall-clock changes while monotonic deadlines remain correct. |

Implementation and qualification for 336–340:

- **336** The x86_64 driver binds the Intel 82540EM (`8086:100e`) in the existing uncached PCI window. It uses bounded legacy DMA rings and reestablishes IPv4 transport state after link recovery. QEMU verified ARP, ICMP, UDP, TCP and link down/up. Static IPv4 is used for this PC profile. PCIe-specific hardware, IPv6 on this driver, and physical throughput remain pending. Reference: [Intel 8254x developer manual](https://www.intel.com/content/dam/doc/manual/pci-pci-x-family-gbe-controllers-software-dev-manual.pdf).
- **337** USB enumeration identifies CDC ECM communication and data interfaces across the device's configurations, validates alternate bulk endpoints, and reads and validates the MAC string on descriptor-only enumeration. Native tests cover invalid associations and MAC strings. QEMU's `usb-net` fixture exposes ECM in a second configuration and passes actual descriptor and MAC enumeration. Configured ECM transfer queues, live DHCP and hotplug are pending. Reference: [USB-IF CDC networking specification](https://www.usb.org/sites/default/files/NCM11.pdf).
- **338** `radio scan`, `radio join [-r|-R] SSID`, `radio status` and `radio disconnect` use a common backend interface. The Pi backend retains the existing guarded password entry and reconnect implementation. QEMU reports that no Wi-Fi backend is available. A second radio driver and physical interoperability remain pending.
- **339** QEMU primary and secondary NICs have independent firewall identities and configurable DNS endpoints (`qnet resolver primary|secondary IPv4 [PORT]`). The existing `qemu` firewall selector matches both. `netguard save` persists the rules and default policy in OurFS v7; normal data mount reloads the validated policy. QEMU verifies secondary-only ingress, DNS cache isolation and IPv4 failover. The existing primary IPv6 path is also exercised. Secondary IPv6 failover, resolver override persistence and equivalent policy execution on RV64/x86_64 remain pending.
- **340** The optional AArch64 boot argument `ouros.clock=rtc` seeds UTC from PL031 or Pi firmware RTC when available and valid. Otherwise UTC remains unset. `ntpdate` uses the existing controlled SNTP exchange; backward correction requires explicit `utc clear`. QEMU tested a valid RTC, invalid RTC fallback, network synchronization and monotonic timer continuity. Physical RTC-less hardware and additional architecture boot policies remain pending.

CI invokes the Intel QEMU test and network boot test, and retains UART logs from the latter.

## 341–345 · Display, input, audio, and power

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 341 | Unify software graphics output across firmware framebuffer and virtual GPU. | Run the same graphical desktop workload on a UEFI framebuffer, Pi HDMI, and VirtIO GPU, with per-profile evidence for resolution, redraw, and fallback to a usable console. |
| 342 | Add first native display-mode programming for a documented GPU family. | Select and change a supported mode, handle connector unplug, and revert after an invalid setting on one reference machine. Retain diagnostics through serial or a fallback console. |
| 343 | Add a shared input stack for keyboards, mice, touchpads, and touchscreens. | Normalize USB and one supported I2C input device, then test layouts, hotplug, focus, pointer motion, and touchscreen coordinates on a graphical session. |
| 344 | Add portable audio device selection and a USB Audio Class playback path. | Switch between two audio outputs, play a known fixture, verify channel mapping and underrun reporting, and recover from unplug without blocking other applications. |
| 345 | Add platform power controls and a cooperative suspend/resume profile. | Exercise shutdown, reboot, lid or power-button events, and idle reporting where applicable. On one supported machine, resume storage, display, input, and network without losing saved data. |

Implementation progress:

- **341** The AArch64 framebuffer console and desktop can render into a persistent VirtIO GPU scanout, alongside the existing firmware framebuffer and ramfb paths. Presentation transfers and flushes the backing resource. The x86_64 EFI path uses the shared terminal renderer for a boot-time pattern, pixel readback and text redraw, with serial fallback. The full x86 desktop workload and physical Pi HDMI comparison remain pending.
- **342** `gpu display 320 240`, `gpu display 400 256`, `gpu display status` and `gpu display off` manage bounded scanout resources. Invalid modes preserve the current output, and allocation failures attempt to restore the previous mode. Display events refresh scanout availability and preserve serial access. Physical GPU mode programming and connector unplug evidence remain pending. [VirtIO 1.1 specification](https://docs.oasis-open.org/virtio/virtio/v1.1/virtio-v1.1.html)
- **343** VirtIO input scales the reported absolute axis range into the desktop coordinate range, accumulates relative motion safely, and accepts touch contact events. Host checks cover extreme signed ranges and saturation. I2C touch devices, physical touchpad/touchscreen verification and broader layout coverage remain pending.
- **344** `audio devices` and `audio select hda|null` switch between HDA and a timed diagnostic sink. The sink exposes periods and underruns. USB Audio Class 1 enumeration validates stereo PCM descriptors and the host test validates 48 kHz stereo packet encoding. USB isochronous endpoint scheduling, physical playback on a second device and audio unplug recovery remain pending.
- **345** `suspend 1..60` synchronizes mounted data, waits for a timer or console input, services deferred work and networking, and refreshes the display after wake. This cooperative idle profile retains initialized devices. Hardware low-power states, lid/power-button events and physical resume verification remain pending.

Local verification passed the media regression suite (GPU rendering, mode replacement, invalid-mode retention, DMA claim cleanup, audio selection, HDA playback, USB Audio Class enumeration, timer and console wake in QEMU), the native media and reboot checks with GCC and sanitized Clang, the PC and Q35 UEFI boot and pixel-readback checks, and the network boot suite (storage and network continuity across cooperative suspend and reboot). USB, framebuffer and desktop graphics checks also passed with Clang, as did the Zero 2 W QEMU boot checks. The Pi 5 header-UART kernel builds successfully. Physical verification requires the relevant equipment.

## 346–350 · Application compatibility and development

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 346 | Define a versioned portable userspace ABI baseline and conformance suite. | Publish required ELF, syscall, signal, polling, process, and filesystem semantics. Run a useful POSIX program corpus on all three architectures and report optional interfaces separately. |
| 347 | Add a shared package compatibility resolver for architecture, ABI, and features. | Install a native package on each target, select the appropriate build from one index, and reject incompatible architecture, ABI, or device requirements before modifying installation state. |
| 348 | Ship a cross-platform runtime for portable application packages. | Run identical signed Wasm packages on all three architectures with explicit file, clock, and socket capabilities. Test interpreter fallback, resource limits, and equivalent fixture output. |
| 349 | Port a practical base utility suite and scripting runtime. | Build and package a maintained shell utility set and one scripting language subset. Run a shared corpus covering text, files, pipelines, exit codes, and UTF-8 across all three targets. |
| 350 | Add native debugging and SDK project scaffolding for all targets. | Build the same sample from an empty SDK project, run it on each architecture, and resolve a crash address to a source line using debug symbols tied to its build ID. |

- **346** SDK v1 exposes the single-threaded `posix_core` profile on AArch64, RV64 and x86_64. It covers POSIX program startup, read-only file descriptors, seeking, EOF and monotonic time. The native common profile includes ELF64 `app_main`, child spawn/wait, shell pipelines, positioned file I/O, and descriptor polling. `UOS_SIGUSR1` interrupts supported native waits. AArch64's wider POSIX surface, including signal handlers, process spawning with POSIX semantics and directory streams, remains an extended profile. See [the SDK profile](../../user/sdk/README.md).
- **347** The portable SDK installer selects by native architecture from one signed catalog, verifies the ELF machine, and applies the same C `compat.txt` resolver as the AArch64 registry before changing the destination. Tests cover missing architecture, unsupported ABI and missing feature requirements, then confirm the installed binary remains intact.
- **348** The SDK installer accepts a signed architecture-independent Wasm payload. UWASM supports explicit file paths, opt-in monotonic clock access, and a single TCP stream connected to an operator-selected IPv4 endpoint. Interpreter fallback, out-of-bounds trapping and identical persisted output run through the shared fixture.
- **349** RV64 and x86_64 now ship the shared text utilities and bounded integer Forth. The fixture covers file reads, UTF-8 preserved through a multi-stage pipeline, grep's no-match status, and a Forth script with a defined word and an assertion.
- **350** The extracted SDK scaffolds and builds a multi-file project on all three targets. `--debug` preserves DWARF. `symbolize` checks the debug ELF against the SHA-256 build ID from the guest child core and resolves the captured PC using addr2line.

Local QEMU runs passed the portable application profile on all three targets. The release workflow runs `scripts/test-portable-apps.py` as a required application qualification check and retains guest UART logs and the per-target report under the SDK artifacts.

## 351–355 · Trust, installation, and service lifecycle

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 351 | Integrate platform boot verification with existing release signatures. | Verify an installed boot chain with enrolled keys on supported UEFI and Pi profiles. Check a signed boot, tampered-artifact rejection, and documented recovery using authorized keys. |
| 352 | Add an optional platform-backed credential store. | Bind a test credential to an available TPM or firmware-backed service and verify enrollment, restart, and recovery. Report the storage policy and capability on systems without that hardware. |
| 353 | Extend the guided installer to UEFI PCs and supported ARM and RV64 profiles. | Select a target by stable identity, preview its layout, boot installed media, and verify root and recovery selection. Reject ambiguous targets and preserve unrelated partitions in dual-disk tests. |
| 354 | Add cross-platform transactional update and recovery contracts. | Qualify signed updates and fallback on UEFI and SBI or board-specific boot paths. Replay interruption before and after activation while preserving application data and the selected known-good boot. |
| 355 | Implement a portable dependency-aware system startup and recovery target. | Boot headless and graphical profiles using declared service prerequisites. A failing noncritical service leaves essential services usable, and a failed critical service exposes an actionable recovery session. |

- **351** The x86_64 and AArch64 EFI loaders report the `SecureBoot` state read from firmware. The guided installer can verify installed factory bytes against an independently signed release manifest. Existing Pi signed A/B checks cover release authorization and slot recovery. End-to-end firmware verification with enrolled UEFI and Pi keys remains pending.
- **352** The optional Linux provisioning helper uses `systemd-creds` with TPM2 and PCR 7 and reports when a usable TPM2 backend is unavailable. Guest credential unseal, hardware enrollment and restart/recovery evidence remain pending.
- **353** The signed guided installer accepts Pi 5, x86 UEFI, AArch64 QEMU and RV64 SBI release artifacts. Preview reports the partition layout and resolved stable disk identity. Disposable-disk rehearsals check ambiguity, tampered readback, unrelated disk isolation and boot. AArch64 and RV64 use separate kernel payloads in these profiles. Physical installation acceptance remains pending.
- **354** The host staging tool builds a separate boot candidate from an authenticated release, updates only the boot range of its copy, and checks that the data partition is byte-identical before publishing. The existing installation remains available as the fallback. Pi uses its existing signed A/B trial path. Automatic UEFI/SBI trial selection and crash recovery after firmware activation remain pending.
- **355** AArch64 shell and desktop startup can run bounded one-shot jobs in dependency order from a boot-volume plan. Failed optional jobs block only their dependents. Failed critical prerequisites leave the monitor available for storage diagnostics or the rescue target. RV64 and x86_64 startup plans and supervised service health integration remain pending.

See [installation, trust, and startup profiles](../installation-profiles.md) for the test scope and operator commands.

## 356–360 · Portability validation and operations

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 356 | Add hardware-in-the-loop runners for multiple platform profiles. | Boot an explicitly registered device, capture serial output and candidate identity, and store a typed result. A missing device is reported as pending and fixtures leave physical disks untouched by default. |
| 357 | Add automated driver fault and durability scenarios across transports. | Inject reproducible timeout, disconnect, and I/O error cases in emulator storage, USB, and network backends. Verify error delivery, bounded reset, and recovery after reboot. |
| 358 | Publish performance and power baselines per hardware class. | Record comparable boot time, idle memory, scheduling latency, storage throughput, network throughput, and available power readings for the selected profiles. Detect regressions only against matched configurations. |
| 359 | Add privacy-filtered, cross-platform support bundles. | Produce a bundle with platform capabilities, version, device state, boot timeline, and crash identifiers. Verify fixture passwords, private keys, and network secrets are excluded. |
| 360 | Publish the compatibility catalog and hardware onboarding process. | Show exact board, firmware, and device IDs, evidence and issue links, and capability maturity. Rebuild the catalog from profiles and reject drift or unsupported claims. |

## 361–365 · New hardware classes and extensibility

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 361 | Qualify a low-memory embedded profile and a physical Pi Zero 2 W bring-up. | Measure memory at boot and under shell and network workloads, and record native SD, console, timer, and power behavior on the board. Publish its headless capability floor. |
| 362 | Add a headless server profile for virtual and physical machines. | Boot without display hardware, automatically provision a test service, bind the intended NIC, and recover through serial after a service or networking failure. |
| 363 | Add a laptop profile covering battery, AC, lid, and input. | On a selected x86_64 laptop, read battery and charging status, exercise lid or power-button events, use built-in input, and complete reboot and a documented suspend cycle. |
| 364 | Establish a repeatable new-architecture bring-up gate. | Select one additional architecture with a supported emulator and maintained toolchain. Demonstrate early console, exception handling, paging, timer, and one userspace executable in its emulator. |
| 365 | Qualify boot over the network on supported firmware. | Boot a verified kernel and read-only root or installer payload through a UEFI network path. Corrupt-payload and timeout fixtures return to an authorized local boot path. |

### Local implementation and verification

- **361** The Zero 2 W SD image and emulator shell/timer checks passed, including allocator snapshots and unchanged SD bytes. Physical board, native networking and power evidence are pending.
- **362** The 128 MiB headless emulator booted the primary-bound echo service and passed byte transfer, service restart and network recovery through serial. Physical platform provisioning is pending.
- **363** The x86_64 UEFI reference delivered an injected fixed power-button event and PS/2 input, then exited cleanly. Physical battery, AC, lid and suspend support remain open.
- **364** The RV32 OpenSBI emulator gate passed console, Sv32 paging, illegal instruction and user access faults, timer interrupt and execution of a separate user ELF.
- **365** Host-side EFI payload digest rejection and read-only local fallback passed. The installed UEFI firmware selected local boot even with a valid PXE fixture. Network boot, actual timeout recovery and firmware-enforced payload authentication remain to be qualified.

See [new hardware classes](../new-hardware-classes.md) for reference configurations, commands and remaining acceptance work.

## 366–370 · Release qualification and platform ownership

| ID | Implementation task | Acceptance |
| --- | --- | --- |
| 366 | Qualify migration of user data and applications between supported profiles. | Move one populated backup between architectures and between disk layouts. Compare file hashes, ownership, settings, and application availability through architecture-specific package reinstall. |
| 367 | Add supported profile release channels and artifact provenance. | Generate release packages, dependency inventories, source and toolchain identities, and compatibility manifests per profile. An independent machine verifies one artifact set against the published inputs. |
| 368 | Run profile-specific extended workloads on physical hardware. | Record desktop work on one PC, headless service work on an ARM or RV64 board, and the Pi 5 daily-use workload. Verify reboot recovery and retain operator, hardware, duration, and image evidence. |
| 369 | Define driver ownership, compatibility policy, and update support windows. | Every supported profile has maintenance contacts, a tested firmware baseline, a rollback procedure, a documented support window, and a process for retiring unsupported hardware. |
| 370 | Qualify and publish the portable OurOS release. | Required hosted jobs, reproducibility, installation, update/rollback, and each supported profile's physical acceptance pass for the exact revision. Publish installers, SDK, checksums, known gaps, and support dates. |

### Implementation and qualification

- **366** Backup restoration now relocates the populated data partition between architecture-specific boot layouts. The release interchange verifies file content, credentials and persistent settings. The SDK contract uses the same migration path before signed native application reinstall.
- **367** Profile channel inventories bind the verified four-target release set, SDK, native boot inventory, source and toolchain provenance, and board profile hashes. Independent host replay remains pending.
- **368** Two-hour physical workload checklists and capture digest validation are available for PC desktop, ARM/RV server and Pi 5 daily use. Hardware execution remains pending.
- **369** The release policy records maintenance roles, issue contact, firmware scope, rollback procedures, a 90-day support window and retirement process. Named physical platform ownership and exact firmware qualification remain open.
- **370** The portable publication gate requires clean matching release artifacts, preview promotion, independent replay and all three physical workloads. Local blocked-verdict verification passed. Publication awaits these prerequisites.

See [portable release qualification](../portable-release.md) for commands and evidence requirements.

## Delivery order and release gates

1. Implement **311–315** first. Freeze the boot context and support-profile schema against the current QEMU baseline before expanding drivers.
2. Advance **316–325** together. Start likely board ports in emulation where available and schedule physical checks once the applicable bus, interrupt, and media paths work.
3. Build the storage, runtime, network, and desktop layers in **326–345**. A platform can qualify headless once its required boot, storage, networking, and lifecycle checks pass.
4. Run **346–355** against all reference architectures. Keep ABI support, installer selection, and update rollback explicit for each profile.
5. Use **356–365** to extend the hardware matrix without losing regression coverage. Acquire hardware based on documented firmware, observable diagnostics, and maintainability.
6. Finish **366–370** on one candidate revision. Track local, emulator, physical, and independent evidence separately. Hardware-dependent acceptance stays pending until a matching capture exists.

Each batch records the exact revision, test commands, artifact hashes, and required capability results. The first supported profiles should cover a physical PC, a Pi 5, a documented non-Pi AArch64 board, and a documented RV64 board. Keep exploratory and emulator-only profiles visible in the compatibility catalog with their evidence scope.

Continue with [tasks 371–430](next-60-tasks-371-430.md) for reliability and general-purpose platform development.
