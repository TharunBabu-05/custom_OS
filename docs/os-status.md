# OurOS: implemented features, required subsystems and drivers

**2026-12-08 status review.** The [extended roadmap](remaining-os-roadmap.md#extended-plan)
tracks current Pi acceptance, remaining work, and the phase sequence through
Phase 70. Since the baseline inventory below, physical Pi 5 hardware checks on
commit `b6d669b` ([December 5 capture](../proofs/pi5-hardware-acceptance-2026-12-05.txt))
and subsequent QEMU/toolchain increments added [OurFS v7](ourfs-v7.md) redo journals,
reflinks, directory snapshots, and persistent UID/GID/mode metadata, the [x86_64](x86_64.md)
UEFI (`BOOTX64.EFI`) + 4-core preemptive AP Ring 3 scheduling, cross-CPU LAPIC TLB shootdowns,
EL0 UDP/TCP sockets over VirtIO-net PCI, and OurFS v7 support, the [RV64](riscv64.md) OpenSBI + multi-hart
`H`-extension Sv39x4 + VU-mode EL0 guest hypervisor, [OurHV](isolation-runtime.md) SMP & NAT networking,
the expanded `/boot/sdk` (`STDIO.H`, `STRING.H`, 32 KiB `ucc` frames), `OurGUI` 64×64
dirty-tile batching and mouse wheel support, and `audiod serve-rt` EDF streaming. Phase 67 added spare-drive A/B partitioning with OurFS v7 formatting (`osinstall`), signed `OUROSOS1` OS release bundles (`osupgrade`, `oscommit`, `osrollback`, `osrecover` backed by `/SLOTSTAT.BIN` and reserved dual ping-pong state sectors), `OUROSKR1` signer rotation (`pkgrotate`), catalog refresh (`pkgrefresh`, persistent `/data/.pkg/trust` and `/data/.pkg/catalog`), sticky `/tmp` and `chown` ownership isolation, and `OSCTL.ELF` (`UOS_SYS_RELEASE` = 141), verified in host and QEMU suites (`scripts/test-release-qemu.py`). Phase 69 added QEMU PL061 GPIO IRQ + `/dev/gpio` and Pi 5 RP1 GPIO IRQ / `I2C` / `SPI` / `PWM` bus drivers (`drivers/gpio/`), SDHCI `CMD24`/`CMD25`/`CMD13` write/flush/recovery and QEMU `sdhci-pci` (`sdhci.c`, `qemu_sdhci.c`), shared `nvme_core` across QEMU and Pi 5 external PCIe (`pcienvme attach`/`detach`), runtime hardware `watchdog` (`arm,sbsa-gwdt` & `brcm,bcm2712-pm`), and Bluetooth HCI H4 UART transport (`bt_hci.c`), verified across new host suites and live QEMU integration (`scripts/test-phase69-qemu.py`). Phase 70 added full-duplex Intel HDA (`hda-duplex` playback + capture, `/dev/audio` read & ioctls, `audiotest duplex`), UAC1 descriptor/PCM verification (`media_audio.c`), VirtIO GPU 2D scanout (`virtio_gpu.c`, `gputest`), YUYV/RGB888->XRGB8888 camera/DT frame pipeline checks (`media_frame.c`, `mediacheck`), and the `rpi_zero2w` Cortex-A53 BCM283x target (`boards/rpi_zero2w/`, `bcm2836_irq.c`, `bcm283x_sd.c`, `MMU_BCM283X`) booting live under QEMU `-M raspi3b` with EL1 MMU, PMM/heap, 100 Hz local timer IRQs, and Arasan SDHCI FAT32 `/boot` (`scripts/test-media-phase70.ps1`, `scripts/test-phase70-qemu.py`).

The Pi verified Phase 63 multicore EL0 batches, demand-zero reservations,
broadcast invalidation for user mapping updates, and cache-maintained RP1
DMA. The current scheduler extends normal shell and program execution to the
boot CPU and all three workers. A four-process batch reached
`measured_peak=4` on the Pi and released the worker resources. [Implementation and acceptance](core-vm-smp.md)

Phase 65 passed the v4-to-v5 archive import and the physical power-cut
test on spare media. The Pi recovered the last committed generation and
successfully wrote a new one. [Storage acceptance](storage-apps.md)

This is an original AArch64 kernel for the tested Raspberry Pi 5 header-UART
setup, with a separate QEMU `virt` target. It is not a complete desktop OS.
There is no universal list of drivers that every OS needs: a serial embedded
system can run without display, audio, Wi-Fi or even a disk. Our target is a
usable, networked Pi OS with persistent files and applications, so those
capabilities are tracked below.

Memory diagnostics report physical, kernel and per-process memory
pressure. Private heap diagnostics distinguish quota, fragmentation and
backing-page failures. [Memory pressure](memory-pressure.md)

The Pi verified private heap quota, fragmentation
and reuse. Page, heap and open-file counts returned to their baselines.
[Pi capture](../proofs/pi5-memory-pressure-2026-11-21.txt)

Earlier hardware evidence covers [single background-job control](shell-jobs.md).
The [new Pi excerpt](../proofs/pi5-shell-jobs-2026-11-15.txt) shows a responsive
parent while SPIN runs, stop/collection with 130, one child started/reaped and
shell exit with code 0, zero live heap pages and restored resources.
The preceding [Pi process capture](../proofs/pi5-process-control-2026-11-15.txt) passes PS
check (12 children started/reaped, code 0) and interactive stop/start (two
children collected), with zero live heap pages and restored resources.
Earlier [allocator](../proofs/pi5-user-allocator-2026-11-15.txt) and
[private-page](../proofs/pi5-user-memory-2026-11-15.txt) checks also pass on Pi.
Broader installed-program/reboot and lifecycle cases retain their own scopes.

Hardware evidence also includes:

- [MMU protection](../proofs/pi5-mmu-usb-protection-2026-11-12.txt): unmapped
  null/guard faults, read-only code/constants and non-executable data.
- [Exceptions, GIC and 100 Hz timer IRQs](../proofs/pi5-timer-irq-usb-2026-11-12.txt):
  register-preserving return, delivered interrupts and responsive foreground.
- [EL0 processes](../proofs/pi5-el0-applications-2026-11-13.txt): private
  mappings, checked calls, preemption, contained faults/timeouts and installation.
- [Writable USB storage](../proofs/pi5-usb-v2-capacity-2026-11-15.txt),
  [v3 directories](../proofs/pi5-persistent-directories-2026-11-15.txt) and
  [restore](../proofs/pi5-data-restore-2026-11-15.txt): bounded commits and
  the specific same-boot file tests shown in those captures.
- [Shell programs](../proofs/pi5-shell-programs-2026-11-14.txt),
  [streams](../proofs/pi5-stdio-2026-11-14.txt),
  [pipes](../proofs/pi5-pipelines-2026-11-14.txt),
  [exec](../proofs/pi5-exec-lookup-2026-11-15.txt) and
  [saved profiles](../proofs/pi5-session-profile-2026-11-15.txt): the recorded
  user-shell paths, cleanup and same-boot profile reload.
- [Networking](../proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt):
  WPA3, DHCP, ARP, DNS and Internet ICMP followed by controlled disconnect.

The header image selects automatic startup, which mounts storage and sets up
the MMU and timer before opening the shell. Manual monitor boot is available
through the firmware command line. [Startup guide](startup.md)

Open hardware checks include the ordinary shell with routed secondary
workers, firmware placement of the DTB at the new address, and the
integrated HDMI and USB keyboard console. Broader memory
stress, atomic overwrite test coverage, and installed-shell persistence
remain tracked in the [extended roadmap](remaining-os-roadmap.md).

## Core OS subsystems

| Subsystem | OurOS now | What remains |
| --- | --- | --- |
| Boot/firmware handoff | AArch64 entry, BSS/stack, primary-core selection, EL2 to EL1; Pi 5 UART boot observed; Pi Zero 2 W (`rpi_zero2w`) boots in QEMU `-M raspi3b` with MMU, PMM/heap, 100 Hz BCM2836 timer IRQs, and Arasan SDHCI FAT32; QEMU x86_64 Multiboot1/2 + `BOOTX64.EFI` (OVMF UART); QEMU RV64 OpenSBI | Physical PC UEFI boot and GOP graphical console, physical Pi Zero 2 W hardware bring-up, additional board/boot protocols |
| CPU/platform discovery | MIDR, current/entry EL, architectural timer frequency, selected DT properties | Broader DT bus/device discovery and feature handling |
| Exceptions | Common 288-byte frame; EL1 return and contained EL0 faults/syscalls/IRQ switching Pi verified | Richer signal/fault policy and emergency stack |
| Physical memory | Order-0 through order-10 buddy lists and coalescing, four-core page magazines under write-back, worker page leases, allocation windows, boundary constraints and per-zone fragmentation reports. Host and QEMU tests cover private-page compaction and recovery from physical exhaustion in general mappings. [Memory pressure](user-memory.md#physical-memory-pressure) | Pi validation of the buddy allocator, magazines and memory pressure recovery |
| Kernel heap | Zeroed size classes with dynamic metadata, contiguous runs and multi-megabyte `kvmalloc` buffers in a shared kernel virtual arena. Empty slabs, metadata and virtual leaf tables return to the PMM. Pi verified concurrent small allocations in the earlier heap. | Physical Pi validation of the virtual heap |
| Virtual memory/protection | Pi-verified private pages, dynamic RW/NX allocation, shared memory, demand-zero reservations, ELF copy-on-write and broadcast TLB invalidation. General mappings add a separate sparse arena, partial protection and unmap, private CoW and shared file writeback. [Core VM and SMP](core-vm-smp.md) · [Address-based mappings](user-memory.md#address-based-mappings) | Physical Pi verification of address-based mappings |
| Interrupts | Pi-verified GICv2/PPI30, IRQ return and BCM compare channel 3 through the bounded SPI dispatcher and deferred callbacks. [Peripheral IRQs](peripheral-irqs.md) | Additional interrupt-driven drivers, IRQ-safe locks and SMP |
| Time | Counter, uptime, 100 Hz CNTP IRQ and cooperative sleep verified on Pi. The Pi passed operator-set UTC, the EL0 query, and trust validity preflight. Libc follows `TZ` (named zones and POSIX rules with DST) and `date` prints local time; QEMU checks a live DST change. [UTC and trust guide](trust-time.md) · [Time zones](trust-time.md#time-zones) | RTC, NTP authentication and multiple-server selection |
| Scheduling | Guarded EL1 task preemption and resumable file hashing, plus EL0 affinity, cpusets, priority inheritance, and partitioned EDF in QEMU. The Pi previously verified weighted EL0 preemption and the opt-in multicore shell. [Scheduler verification](realtime-scheduler.md) · [Pi shell capture](../proofs/pi5-core-smp-vm-dma-2026-11-27.txt) | General EL1 syscall and driver preemption, default multicore startup, and Pi verification of the new paths |
| Processes/system calls | Pi-verified descriptor lifecycle, seven-stage pipelines, named IPC, descriptor passing, signals, structured stop reports and expanded process inventory. Foreground fork adds private copy-on-write and regular file inheritance. Foreground threads share the leader's address space and have independent guarded stacks, FP/SIMD state and thread pointers. [Process capacity](remaining-os-roadmap.md#process-and-service-capacity) · [Process fork](core-vm-smp.md#process-fork) · [Shared-address-space threads](core-vm-smp.md#shared-address-space-threads) | Thread-safe libc and worker I/O, fork inheritance for explicit VM regions and additional I/O objects, broader process credentials and access control |
| Programs/runtime | Segmented ELF loader with larger sparse images, PIE with ASLR and shared libc, 218 userland ELF programs, 143 syscall IDs (0–142), 8 foreground process slots and 3 supervised service slots by default, plus the on-device SDK (`/boot/sdk/` with `STDIO.H`, `STRING.H`, `libuos.a`), `ucc` 32 KiB local frames, and `uwasm` native `i32` JIT emitters with one-way W^X (`UOS_MAP_JIT`) across AArch64, `x86_64`, and `RV64`. The Pi verified separate RX, RO and RW segments, named app lifecycle, signed packages, native assembly/C linking, Wasm, and a pinned HTTPS ELF download. [ELFCHK capture](../proofs/pi5-segmented-elf-2026-11-28.txt) · [Storage and apps](storage-apps.md) · [Package download test](package-download.md) | Broader POSIX compatibility, Pi validation of `/boot/sdk`, and Pi validation of `uwasm` JIT |
| Filesystem namespace | RAMFS `/`, read-only FAT32 `/boot`, opt-in writable `/exchange`, live `/proc` and `/dev`, opt-in `/data`; 16 owned generation-checked file handles with path leases, exclusive creation, append, metadata, positioned I/O, and resize. [File handles](file-handles.md#phase-27-el0-file-handles) | Preemptive driver synchronization, broader POSIX permissions edge cases, and general disk-backed `/` root |
| Persistent files | The Pi verified v4 archive import into v5, cold-power retention and staged-write recovery on spare media. V5 supports 32 nodes and 32 KiB files. Experimental v6 adds larger extent volumes, and [OurFS v7](ourfs-v7.md) adds 4 KiB SHA-256 checksummed extents, multi-level indexed extent trees, dynamic direct/indirect inode table expansion (`OURFS_V7_INODES = 4096`), redo journals, copy-on-write reflinks, single- and multi-transaction staged directory snapshots, `fsck-v7 --repair` / monitor `datarepair` recovery, and persistent UID/GID/mode ownership + umask (`OURFS_V7_OWNERS`). [Storage and apps](storage-apps.md) | Physical spare-media v6/v7 cut testing |
| Shell | Pi-verified redirection, command lists, PID selection, `source`, four background jobs and seven-stage binary pipelines. The terminal tools add timed key reads, a pager and a small editor. [Shell workflows](shell-workflows.md#terminal-tools) | Pi verification of the new terminal tools, including HDMI and USB keyboard |
| Networking | WPA3/SAE, DHCP, ARP, IPv4, ICMP, DNS, UDP, TCP open and listen. The Pi passed wired UDP echo, a checksummed 16 KiB TCP exchange with half-close, and a wired DHCP bind. QEMU adds virtio-mmio, `x86_64` VirtIO-net PCI EL0 UDP/TCP (`192.0.2.2/24` and loopback), IPv6 SLAAC, DHCPv6, RFC 4861 neighbor reachability, dual-stack listeners and IPv6-only operation over IPv4 link-local, UDP/TCP, and session-scoped loopback at `127.0.0.1` and `::1`. `ntpdate` sets kernel UTC from an SNTP peer, and `ntp start` keeps it synchronized by slewing and tuning the clock rate. [Continuous NTP](trust-time.md#continuous-ntp) `httpget` and `tcpsrv` implement bounded HTTP/1.1 keep-alive and chunked transfers. [Background Wi-Fi](background-networking.md) · [TCP sockets](tcp-sockets.md) · [Wired DHCP](../proofs/pi5-wired-dhcp-bound-2026-11-27.txt) | virtio PCI transport on AArch64, IPv6 on Pi interfaces, simultaneous external routes, and broader DHCP renewal/rebinding coverage |
| Security | Reservation-aware allocation, kernel/user page isolation, RW/NX, hardware PAN, stack canaries, and checked user copies. The Pi passed pinned TLS 1.3 encrypted echo, measured boot replay, ARM crypto checks, keyring, and hash-chained audit verification. TLS stream client and server support P-256 with AES-128-GCM and explicitly trusted P-256 CA chains for the client. `accountadd` and `login` use a protected salted PBKDF2-SHA256 database, and `OurFS v7` persists Unix ownership/mode metadata across reboots. [Live TLS test](tls-live.md) | General-purpose PKIX expiry/public root trust validation, authenticated privilege delegation, A/B watchdog rollback on Pi hardware, and independent review |
| Virtualization (`OurHV` & `RV64` `H`) | QEMU AArch64 [OurHV](isolation-runtime.md) runs multiple 2-vCPU guests concurrently across secondary host cores (`smpstart` + `smpirq on`) with v3 checkpoints, VirtIO blk/console/net/9P, host uplink NAT/routing over `qnet` (`ourvm --nat`, `natcheck`, `natpeercheck`), page deduplication, and self-hosted nested OurOS EL0 shells (`ourvm kernel` / `kernelcheck`). QEMU RV64 adds multi-hart `H`-extension Sv39x4 + stage-1 `vsatp` VU-mode EL0 virtualization over `/dev/ourhv` (`RVHV.ELF` / `RVGUEST.BIN`) with SBI HSM/IPI/TIME/DBCN/SRST hypercalls ([riscv64.md](riscv64.md)). | RV64 `H` guest checkpoints, VirtIO device passthrough/emulation in RV64 VS guests, and >2-hart scaling |
| Multicore/concurrency | The Pi verified three EL1 workers, SGIs, cancellation, page leases, and TLB invalidation on four CPUs. EL0 lanes can serve cached FAT reads, selected RAMFS reads and overwrites, descriptor seeks, and connected numbered TCP/UDP transfers during a scheduling round. QEMU device routes support automatic worker selection. `x86_64` schedules Ring 3 processes and shared-MM threads preemptively across all 4 CPUs (BSP + APs via per-CPU LAPIC timers and `RESCHED` IPIs) with synchronous cross-CPU LAPIC `TLB` shootdown IPIs, and `RV64` dispatches dual-hart `H`-extension guest vCPUs/VMs concurrently via SBI IPIs. | General syscall preemption and parallel mutations; `x86_64` EDF/cgroup policies and >2-hart interactive U-mode shell scheduling on `RV64` |
| Diagnostics/testing | UART logs, QEMU GDB over UART1, `udbg` watchpoints, `ucrash`, `ustrace`, `upcap`, symbolic EL1/EL0 traces and ELF cores, Perfetto `flightview` captures, DPOR concurrency checks, seeded syscall and power-cut fixtures, reproducibility checks, and Clang sanitizer CI. [QEMU debugging](debugging.md) · [Workflow](../.github/workflows/verify.yml) | Longer hardware soak tests, broader syscall coverage, physical HDMI/audio runs, and FAT32 recovery |
| Build/update/install | Windows-native build, deterministic reproducible artifacts, FAT image and checked boot updates, spare-drive dual-slot A/B + OurFS v7 installer/upgrade/commit/rollback/recovery (`osinstall`, `osupgrade`, `oscommit`, `osrollback`, `osrecover`, `/SLOTSTAT.BIN`), explicit backup conversion, on-device signed multi-file/multi-arch package builder/installer (`pkgbuild` / `pkginstall` with `OUROSRP2` catalogs), signed `OUROSIX2` catalog discovery and refresh (`pkgbuild discover`, `pkgget discover`/`refresh`, `pkgrefresh`), `OUROSKR1` signer rotation (`pkgrotate`, persistent `/data/.pkg/trust`), and `osctl` (`UOS_SYS_RELEASE`). [Storage and apps](storage-apps.md) | Physical Pi validation of the spare-drive installer, A/B watchdog recovery, signer rotation, and multi-arch discovery |

The v4 format supports 16 persistent nodes and 16 KiB files, and the default
Pi release v5 format supports 32 nodes and 32 KiB files. Experimental v6 adds
larger extent volumes, and checked [OurFS v7](ourfs-v7.md) adds SHA-256 verified
4 KiB extents, multi-level extent trees, dynamic inode expansion, redo journal
replay, reflinks, multi-transaction directory snapshots, `fsck-v7`/`datarepair`
recovery, and persistent ownership/mode metadata on QEMU. The volatile root `/`
uses RAMFS while persistent data lives under `/data`.

## Drivers and platform support

| Driver/interface | Status and scope |
| --- | --- |
| PL011 serial UART | Working on QEMU and the tested Pi 5 RP1 GPIO14/15 header console; firmware setup preserved on Pi |
| Architectural timer | Counter/frequency and 100 Hz NS physical timer IRQ via PPI30, `timerstart`/`timerstop` and asynchronous register-preservation test verified on Pi |
| Interrupt controller (GIC) | Pi-verified GICv2 timer, peripheral SPI, and banked SGI paths for secondary workers. The driver preserves full IAR/EOIR tokens and quarantines unexpected sources. |
| Device-tree reader | Bounded memory/reservation and selected device/property readers; not a general driver bus |
| RNG200 | Pi hardware source, conditioning and engineering failure checks implemented; used by SAE/DNS/ping |
| PCIe/RP1 | Uses validated firmware-selected Pi windows and DMA handoff. The external link monitor reads BCM2712 link state. QEMU NVMe passes read, write and flush with 512-byte and 4 KiB namespaces. Pi endpoint enumeration and NVMe I/O remain open. |
| xHCI USB host | Experimental polled controller ownership/DMA, direct USB2 enumeration and transfers; verified with the test pendrive |
| USB mass storage | BOT + SCSI sectors/capacity, WRITE10 and WCE=0 synchronous `/data` writes verified on Pi; no UAS or general USB3/hub support |
| QEMU virtio block | Read-only block path tested in QEMU; not a Pi hardware driver |
| Pi SDHCI storage | Pi-verified read-only microSD initialization and reads at the first and last sectors. [MicroSD capture](../proofs/pi5-microsd-tail-2026-11-24.txt) |
| Wi-Fi SDIO | Pi power/pins/400 kHz SDIO/F1/F2/backplane/firmware/FullMAC control implemented and verified |
| Wi-Fi station/authentication | WPA3-Personal SAE + required PMF and data key setup, foreground DHCP/DNS/ping verified on Jack's; not general long-lived station management |
| GPIO/pin control | Limited WLAN power/mux setup and firmware-initialized UART; no general user GPIO API |
| USB keyboard/mouse (HID) | Pi-verified direct boot-keyboard reports and shell typing. Integrated shell input, boot mouse buttons, hub topology, pointer reconnect, `umux` pane focus, and mouse wheel file-browser scrolling (both USB 4-byte boot reports and VirtIO `REL_WHEEL`) passed QEMU with USB boot storage. General HID descriptors and Pi mouse/hub acceptance remain open. [Keyboard capture](../proofs/pi5-usb-keyboard-live-sd-host-2026-11-24.txt) · [Local console](hdmi-framebuffer.md) |
| HDMI/display/framebuffer | Firmware framebuffer discovery, UTF-8 text rendering and keyboard-driven shell startup. QEMU ramfb verified PTY windows with resize, `64×64` dirty-tile batching, modal confirmation dialogs, wallpaper, clipboard, Control Center, and BMP/PNG display. `OurGUI` adds independent EL0 `GUICOMP`, `UTERM`, and `UFM` clients over local sockets. Physical Pi HDMI/USB console verification remains open. [Display guide](hdmi-framebuffer.md) |
| Graphics/GPU acceleration | VirtIO GPU 2D (`virtio-gpu-device`) scanout, transfer, flush, and detach verified in QEMU (`gputest`); Pi 5 `brcm,2712-v3d` hardware and desktop 3D (`cube3d` uses software rasterization) remain pending physical/driver work |
| Ethernet | Pi 5 PHY, GEM DMA, UDP, TCP, configurable IPv4 and inbound ARP and ICMP replies verified on a direct cable. [Platform driver plan](platform-driver-plan.md#phase-18-configurable-ethernet-ipv4-and-inbound-reachability) |
| Bluetooth | Optional; not implemented |
| Audio | Firmware media inventory and WAV edits passed on the Pi. QEMU Intel HDA (`hda-duplex`) passed full-duplex playback + capture (`audiotest duplex`), `/dev/audio` read and `UOS_IOCTL_AUDIO_INFO`/`UOS_IOCTL_AUDIO_CAPTURE` ioctls, UAC1 descriptor validation, and simultaneous shared-memory PCM streams through `audiod` (`serve` and EDF `serve-rt`). Physical Pi audio backends remain open. [Pi capture](../proofs/pi5-serial-batch-pass-2026-11-24.txt) · [QEMU audio](hdmi-framebuffer.md#qemu-desktop-and-audio) |
| I2C/SPI/PWM/general GPIO | Add for attached peripherals as needed; not general-purpose drivers yet |
| RTC/watchdog/power/reboot | Pi RTC write/readback, UTC sync, throttle flags, and storage remount after a firmware halt request were observed. The updated alarm query returned the disabled state on the Pi. [Phase 20 plan](platform-driver-plan.md#phase-20-rtc-and-power) · [Alarm capture](../proofs/pi5-media-pass-2026-11-24.txt) |
| Thermal/fan management | AVS temperature and firmware power-state monitoring, with opt-in PWM duty control on a firmware-configured Pi 5 fan channel. Host tests cover the temperature curve and hysteresis. PWM control still needs a run on a Pi with a fan attached. |
| Camera, touch, other sensors | YUYV/RGB888 to XRGB8888 camera/frame pipeline conversion (`mediacheck`) and Pi 5 CSI (`rp1-cfe`), ISP (`pispbe`), and DSI (`rp1dsi`) DT inspection covered in host/QEMU tests; physical camera, DSI, and sensor hardware drivers remain open |
| NVMe/SATA/other storage | Optional extra transports, not covered by the USB BOT or SD handoff driver |

A driver for one device class does not support every USB device. The Pi 5's
RP1/peripheral setup also does not automatically apply to Pi Zero 2 W, Jetson,
x86 laptops or RISC-V boards. Our shared C services are reusable; each platform
still needs its own boot, interrupt, peripheral and device implementations.

## Development order

The [extended roadmap](remaining-os-roadmap.md#extended-plan) tracks the
next stages for local hardware, system installation, networking and drivers.
The [kernel plan (tasks 522–561)](kernel-plan-522-561.md) covers the kernel
execution model, memory management, scheduling, processes and the VFS.
The [next plan (tasks 562–621)](ouros-plan-562-621.md) adds 25 new features
and 35 upgrades across the kernel, storage, networking, security, the
desktop, developer tools, portability and reliability.
