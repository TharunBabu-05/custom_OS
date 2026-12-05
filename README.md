<p align="center">
  <img src="docs/assets/hero.svg" width="100%" alt="OurOS. From first instruction to real silicon. Original AArch64 kernel with observed Raspberry Pi 5 boot." />
</p>

<p align="center">
  <a href="#the-hardware-receipts">Hardware proof</a> &nbsp; / &nbsp;
  <a href="#boot-it-yourself">Build &amp; boot</a> &nbsp; / &nbsp;
  <a href="#inside-the-kernel">Architecture</a> &nbsp; / &nbsp;
  <a href="#the-next-frontier">Roadmap</a>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/architecture-AArch64-65e6bb?style=for-the-badge&amp;labelColor=111f30" alt="Architecture: AArch64" />
  <img src="https://img.shields.io/badge/hardware-Pi_5_boot_observed-65e6bb?style=for-the-badge&amp;labelColor=111f30" alt="Pi 5 kernel boot observed" />
  <img src="https://img.shields.io/badge/built_with-C_%2B_Assembly-ffd17d?style=for-the-badge&amp;labelColor=111f30" alt="Built with C and assembly" />
  <img src="https://img.shields.io/badge/workflow-Windows_native-62c1f1?style=for-the-badge&amp;labelColor=111f30" alt="Windows native build workflow" />
</p>

<p align="center">
  <a href="https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml"><img src="https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml/badge.svg" alt="OurOS verification workflow" /></a>
  <a href="https://github.com/TharunBabu-05/custom_OS/commits/main"><img src="https://img.shields.io/github/last-commit/TharunBabu-05/custom_OS?style=flat-square&amp;color=65e6bb&amp;labelColor=111f30" alt="Latest repository commit" /></a>
  <a href="https://github.com/TharunBabu-05/custom_OS/stargazers"><img src="https://img.shields.io/github/stars/TharunBabu-05/custom_OS?style=flat-square&amp;color=ffd17d&amp;labelColor=111f30" alt="GitHub stars" /></a>
  <a href="https://github.com/TharunBabu-05/custom_OS"><img src="https://img.shields.io/github/languages/top/TharunBabu-05/custom_OS?style=flat-square&amp;color=62c1f1&amp;labelColor=111f30" alt="Most used repository language" /></a>
</p>

<h1 align="center">The kernel is on the board.</h1>

OurOS is an original AArch64 operating system written in C and assembly.
On the tested Raspberry Pi 5, it boots from USB into a serial shell, mounts
read-only `/boot` and persistent `/data`, and enables MMU protection and the
timer. Run `df` in the shell to inspect the mounts, `exit` to reach the kernel
monitor, or `startup` at the monitor to reopen the shell.
[Boot and update guide](docs/boot-updates-tharun_verified.md)

The current build produces **154 userland ELF programs**. The OurOS syscall ABI
defines **137 syscall IDs (0–136)**, including fork, process credentials, IPv6 sockets, demand-paged reservations
and a microsecond clock.
The default capacity is **8 foreground process slots and 3 supervised service
slots**. Set either limit to zero with `proclimits` to admit tasks as
resources allow. The kernel also supports nested process trees,
named IPC, and pipelines of up to 7 stages.
[Application build list](scripts/build-apps.ps1) · [Syscall ABI](include/user_abi.h) ·
[Process limits](include/process.h)

The QEMU target has a virtio-mmio Ethernet driver and uses the same IPv4 UDP
and TCP stack as the Pi. The virtual link also supports IPv6 router discovery,
SLAAC, and TCP and UDP sockets. The monitor provides `qnet`, `ntpdate`, and
`accountadd`. EL0 includes `httpget`, HTTP and TLS modes in `tcpsrv`, and `login`.
It also provides `fw` packet filtering, `doh` for authenticated DNS, `ssh`
for key-authenticated remote sessions, and `webstat` for live browser telemetry.
TCP supports NewReno and CUBIC, selectable with the monitor's `tcpcc` command.
[Network services and QEMU tests](docs/tcp-sockets.md#network-services-in-qemu)

[QEMU tunnels, discovery, Raft, and HTTPS](docs/distributed-networking.md)
The TLS chain profile uses explicitly trusted P-256/SHA-256 roots. Account
sessions apply a UID, GID, and capability mask, with an administrator at the
kernel monitor provisioning accounts.

QEMU supports a 1280×800 ramfb desktop with four independent PTY shell windows,
virtio keyboard and pointer input, a file browser, and PNG/BMP image viewing.
The framebuffer terminal decodes UTF-8 and renders box drawing at 8×16 or 16×32.
`audiod` mixes shared-memory audio streams into Intel HDA. QEMU also provides an
NVMe diagnostic with opt-in writes to a marked scratch disk. The `forth` shell
command compiles and runs integer Forth words interactively or from a source file.
[Display and audio commands](docs/hdmi-framebuffer.md#qemu-desktop-and-audio)

QEMU can assemble two NVMe disks as RAID-1 or RAID-0, expose the array at
`/dev/md0`, and mount a read-only ISO-9660 volume at `/mnt/iso`. The mirror
starts with member zero as the authoritative copy. `md rebuild 1` populates
the second member. The array configuration is held in memory.

`ubackup` stores SHA-256-addressed 4 KiB chunks with LZ4 compression, verifies
Merkle manifests, and sends incremental differences over TCP or TLS 1.3.
`ufuse` serves TAR, ZIP, HTTP, and local-directory providers at `/mnt/fuse`
through `/dev/fuse`. The bridge supports one administrator-owned mount and
positioned writes to existing files on the local-directory provider.
`usynth` streams mono/stereo IMA ADPCM and up to eight FM or wavetable voices
through `audiod`.

QEMU `virt` also supports a UEFI boot path that reads ACPI tables for CPU,
PSCI, GICv2, timer and PCIe discovery. `pciscan bars` reports bridge topology
and endpoint BARs. NVMe can route MSI-X to an SMP worker or run in an
SMMUv3 DMA domain. VirtIO supplies entropy and handles host balloon requests.
`cpuidle` reports each CPU's active, WFI and WFE time in microseconds.
[QEMU platform checks](docs/qemu-platform.md)

The security ABI exposes boot measurements, kernel-isolated keys and a
tamper-evident audit log. An opt-in image profile enforces signatures on EL0
applications and their libraries. AES, SHA-256 and GCM use ARM Crypto
Extensions when the CPU provides them. [Boot integrity and cryptographic services](docs/integrity.md)

## The hardware receipts

| Verified on Raspberry Pi 5 | Recorded result |
| :--- | :--- |
| Core process model | `CORECHK.ELF` passed shared memory, permission-limited descriptor transfer, timed blocking, signals, fault reporting, and cleanup. Later runs verified nested process trees, named IPC, seven-stage binary pipelines, and three supervised services. [CORECHK](proofs/pi5-core-os-2026-11-24.txt) · [Process trees](proofs/pi5-process-trees-2026-11-25.txt) · [Named IPC](proofs/pi5-named-ipc-2026-11-26.txt) · [Pipelines and jobs](proofs/pi5-core-smp-vm-dma-2026-11-27.txt) · [Services](proofs/pi5-services-2026-11-26.txt) |
| Secondary CPU workers, phases 41–46 | The Pi started three EL1 workers and exercised GICv2 SGIs, shared work queues, TLB invalidation, and page leases. A separate GICv2 test verified peripheral SPIs and deferred handlers. [Worker milestones](docs/secondary-cpus.md) · [SGI capture](proofs/pi5-interprocessor-irqs-2026-11-26.txt) · [Page leases](proofs/pi5-smp-page-leases-2026-11-26.txt) · [Peripheral IRQs](proofs/pi5-peripheral-irqs-2026-11-22.txt) |
| Multicore EL0 and memory, phase 63 | Three secondary CPUs ran EL0 slices concurrently. Demand-zero paging, all remap stages across four cores, and two cache-maintained RP1 DMA transfers passed. The multicore shell reaped all 23 children and resource claims returned to baseline. [Pi capture](proofs/pi5-core-smp-vm-dma-2026-11-27.txt) |
| Wired Ethernet and DHCP | The Gigabit-capable RP1 GEM driver passed link negotiation, ARP, ICMP, UDP, and outbound TCP on the tested 100 Mbps link. Both endpoints matched the 16 KiB TCP echo digest, and the Pi received the final reply after a write half-close. The Pi bound a wired DHCP lease and the Windows fixture logged three renewal ACKs. [IPv4](proofs/pi5-ethernet-ipv4-pass-2026-11-24.txt) · [TCP and UDP](proofs/pi5-gem-tx-ring-2026-11-27.txt) · [DHCP](proofs/pi5-wired-dhcp-bound-2026-11-27.txt) |
| Wi-Fi and TLS 1.3 | WPA3/SAE, DHCP, DNS, Internet ICMP, and automatic hotspot reconnection have Pi evidence. `TLSCHK.ELF` passed handshake transcript checks, `TLSECHO.ELF` completed a pinned TLS 1.3 encrypted echo, and `PKGGET.ELF` downloaded and verified an ELF over HTTPS. [Wi-Fi and DNS](proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt) · [Reconnect](proofs/pi5-hotspot-reconnect-2026-11-22.txt) · [TLS transcript](proofs/pi5-tls-transcript-2026-11-22.txt) · [Live TLS](docs/tls-live.md#local-verification) · [HTTPS download](proofs/pi5-package-download-2026-11-22.txt) |
| Persistent storage and apps | The USB-backed v5 filesystem retained files and installed apps across a cold power cycle. The Pi also verified named-app install, upgrade, rollback, and uninstall, plus signed multi-file packages and dependencies. On spare media it imported a v4 archive, recovered the last committed v5 generation after a physical power cut, and committed a new write. [Storage and apps capture](proofs/pi5-storage-apps-2026-11-24.txt) · [Migration and power cut](proofs/pi5-storage-migration-power-cut-2026-11-27.txt) |

See the [Pi capture index](proofs/README.md) for the recorded test results and
the [remaining roadmap](docs/remaining-os-roadmap.md) for open work.

The repository includes an [archived Pi 5 header-console disk ZIP](image_files/OurOS-Pi5-header-experimental-sd.zip).
Extract the `.img` before flashing. To reproduce the current source build, use
the Pi build command below. [Image archive and cleanup](docs/image-archive.md)
<p align="center">
  <img src="docs/assets/boot-replay.gif" width="100%" alt="Animated illustration replaying captured OurOS startup, CPU information, uptime and echo commands." />
  <br />
  <sub>Animated illustration of the captured session. Some output is shortened for readability; timing is illustrative. Original proof screenshots are below.</sub>
</p>

<details>
<summary><strong>Prefer a still image? Open the static console illustration.</strong></summary>

![Static illustration of the captured terminal commands](docs/assets/boot-replay-still.png)

</details>

<table>
  <tr>
    <td width="33%" valign="top"><strong>01 / Firmware loads</strong><br /><br /><a href="proofs/Screenshot%202026-11-08%20154310.png"><img src="proofs/Screenshot%202026-11-08%20154310.png" width="100%" alt="Original PuTTY screenshot showing RP1 UART initialization and firmware loading the kernel." /></a><br /><sub>The boot firmware finds the image and device tree.</sub></td>
    <td width="33%" valign="top"><strong>02 / Our code starts</strong><br /><br /><a href="proofs/Screenshot%202026-11-08%20154352.png"><img src="proofs/Screenshot%202026-11-08%20154352.png" width="100%" alt="Original PuTTY screenshot showing the OurOS boot banner and EL2-to-EL1 transition." /></a><br /><sub>The kernel prints its own banner and opens the monitor.</sub></td>
    <td width="33%" valign="top"><strong>03 / Commands respond</strong><br /><br /><a href="proofs/Screenshot%202026-11-08%20154407.png"><img src="proofs/Screenshot%202026-11-08%20154407.png" width="100%" alt="Original PuTTY screenshot showing working help, info, uptime, echo, cpuinfo and meminfo commands." /></a><br /><sub>Serial input, CPU registers and the timer are accessible.</sub></td>
  </tr>
</table>

<p align="center"><sub>Click any original screenshot to inspect it at full resolution.</sub></p>

| Captured on real hardware | Observed result |
| :--- | :--- |
| Board build | `rpi5-header` · Raspberry Pi 5 · Cortex-A76 |
| Privilege transition | Entered **EL2**, running **EL1** |
| CPU identification | `MIDR=0x00000000414fd0b1` |
| Physical counter frequency | `54,000,000 Hz` |
| Console | RP1 UART0 · `0x1c00030000` · 115200 8N1 |
| Firmware device-tree pointer | `0x0000000000200000` |
| Timer advancement | `uptime_seconds=26` → `29` |
| Command round trip | `echo pi5-ok` → `pi5-ok` |

[Hardware verification record](docs/pi5-hardware-verification.md) · [Original proofs](proofs/) · [Development log](docs/development-log.md)

<details>
<summary><strong>Later hardware milestones: memory and writable RAM files</strong></summary>

![Physical memory allocator tests](proofs/Screenshot%202026-11-08%20174124.png)
![RAM root filesystem and MB/MiB memory details](proofs/Screenshot%202026-11-08%20181454.png)

These early captures show the physical page allocator and RAMFS before the
later storage, networking, and user-mode tests.

</details>

## Inside the kernel

<p align="center">
  <img src="docs/assets/boot-path.svg" width="100%" alt="Implemented boot path: firmware, AArch64 entry, board initialization, kernel services and serial monitor." />
</p>

OurOS uses a modular monolithic kernel. After `smpstart` and `smpirq on`,
ordinary ELF launches and the shell can schedule EL0 slices on the boot
CPU and up to three secondary CPUs. Each CPU can serve selected scalar
syscalls and use the shared page allocator. The boot CPU serializes process
mutations and drivers. QEMU exercises EL1 timer preemption on guarded task
stacks, and EL0 priority inheritance, CPU affinity, and deadline scheduling.
A four-process batch overlapped on all four CPUs on the Pi.
[Multicore scheduling and memory](docs/core-vm-smp.md) ·
[Kernel tasks](docs/kernel-tasks.md) · [Scheduler verification](docs/realtime-scheduler.md)

| Subsystem | Implementation |
| :--- | :--- |
| Boot and interrupts | AArch64 EL1/EL2 entry, device-tree discovery, GICv2, architectural timer, peripheral SPI dispatch, and SGIs |
| Memory and isolation | 4 KiB physical pages, dynamic slab metadata and multi-megabyte virtual kernel buffers, protected kernel and user mappings, private ELF address spaces, file-backed snapshots, shared mappings, demand-zero pages, broadcast TLB invalidation, and write-back caching with the instruction cache on by default (`ouros.cache=nc` turns it off) |
| Processes and IPC | ELF loading and exec, nested process trees, weighted EL0 scheduling, named IPC, descriptor passing, signals, fault records, timed waits, and per-process FP/SIMD state. Applications link against `libuos.a`, a static library with formatting, strings, parsing, sorting, and allocation routines. |
| Shell and services | Interactive shell with completion, globbing, subshells and heredocs, redirected I/O, seven-stage pipelines, job suspension, four virtual consoles, and three supervised services by default |
| Filesystems and storage | Writable RAMFS, FAT32 with opt-in file writes, and persistent v4–v6 data volumes. Live `/proc` reports, `/dev` nodes, RAMFS and v6 links and permissions, and gzip/LZ4 tooling are described in [Filesystem namespaces](docs/filesystem-namespaces.md). |
| Networking | WPA3/SAE station sessions, RP1 Ethernet, DHCP, ARP, IPv4, ICMP and DNS, UDP sockets, and bounded TCP with listen/accept, a 4 KiB sliding send window, half-close and a DHCP-provided default route. User applications exercise pinned P-256 TLS 1.3 and HTTPS downloads. |
| Packages | Managed ELF versions with rollback, and signed multi-file repositories with dependency validation, on-device builds, and installer commands. [Storage and apps](docs/storage-apps.md) |
| Native development | AArch64 assembler, optimizing integer C compiler, static linker and archiver, source and instruction debugger, libc heap tracing, and a WebAssembly interpreter. Includes a parallel dependency builder, unified diff and patch, and a persistent B+Tree database. [Shell workflows](docs/shell-workflows.md#native-development-tools) |
| Tracing and verification | Per-CPU flight recorder, verified syscall and network probes, bounded concurrency model, QEMU benchmarks, and reproducible image checks. [Tracing and verification](docs/tracing-verification.md) |
| Platform drivers | PL011, timer and GICv2, USB xHCI/BOT, microSD reads, GPIO, PCIe and RP1 diagnostics. The local console combines the firmware framebuffer and USB boot-keyboard input. |

### Source map

| Path | What lives there |
| :--- | :--- |
| [`arch/aarch64/`](arch/aarch64/) | CPU entry, exception vectors, MMU control, context switching, and secondary CPU bring-up |
| [`boards/`](boards/) | Pi 5 and QEMU board setup |
| [`boot/rpi5/`](boot/rpi5/) | Firmware configuration, device-tree asset pins, and boot notes |
| [`drivers/`](drivers/) | UART, timer, interrupts, xHCI and USB storage, SD/SDIO, radio, RNG, and framebuffer |
| [`drivers/platform/`](drivers/platform/) | Pi firmware mailbox and health queries, PCIe, RP1 discovery, GEM Ethernet, DMA, and MSI-X diagnostics |
| [`filesystem/`](filesystem/) | VFS, RAMFS, FAT32, and persistent snapshot and extent formats |
| [`kernel/core/`](kernel/core/) | Monitor and console commands, boot and storage setup, app management, and package installation |
| [`kernel/memory/`](kernel/memory/) | Physical page allocation, kernel heap, MMU table policy, and SMP page leases |
| [`kernel/process/`](kernel/process/) and [`kernel/scheduler/`](kernel/scheduler/) | ELF loader, process and syscall handling, user memory, scheduling policy, kernel tasks, and network worker |
| [`include/`](include/) | Kernel interfaces and the OurOS user syscall ABI |
| [`lib/`](lib/) | Freestanding memory and crypto, WPA3/SAE primitives, TLS 1.3, and HTTP download parsing |
| [`network/`](network/) | Ethernet/IPv4 data paths, ARP/ICMP, DHCP, DNS, UDP, TCP, and named local sockets |
| [`user/applications/`](user/applications/) | EL0 shell, commands, utilities, demos, and acceptance programs |
| [`user/runtime/`](user/runtime/) | ELF entry and linker layout, syscall wrappers, allocation, and reusable file, stream, and network helpers |
| [`linker/`](linker/) | Kernel image and memory layouts |
| [`scripts/`](scripts/) and [`tests/`](tests/) | Build, image, and update tooling, plus host and emulator tests |
| [`proofs/`](proofs/) and [`docs/`](docs/) | Pi captures, architecture, driver status, and developer guides |

## Boot it yourself

Run `edit /tmp/note` for full-screen editing. Use Ctrl+S to save, Ctrl+F to find,
Ctrl+R to replace, Ctrl+Q to quit, and Ctrl+X to discard. `edit -l PATH` opens
the line editor. Text size is limited by the writable volume and the process memory
budget. The visual editor saves ASCII text with LF line endings.

Use Ctrl+Z to suspend a foreground job, `jobs` to list it, and `bg` or `fg` to
resume it. `top` refreshes per-CPU EL0 usage, memory, and process stats.
At the monitor, `appvts` starts four shells. Use Alt+F1 through Alt+F4 with a USB
keyboard or Ctrl+^ followed by 1 through 4 on serial. A framebuffer mirror
restores the selected screen. Serial shows the focus change in its transcript.

Shell expansion supports `*` and `?` in the final path component, remains
within the existing eight-argument ABI, and reads literal heredoc bodies.
The enlarged `SHELL.ELF` runs from `/boot` and fits in v5 and v6 `/data`.

The primary workflow runs on **native Windows PowerShell**. WSL is optional.
The setup script downloads and verifies the pinned portable GNU AArch64 tools,
QEMU and extraction utilities into the ignored `.dist/` directory.

```powershell
git clone https://github.com/TharunBabu-05/custom_OS.git
cd custom_OS
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/setup-windows.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target virt
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/run-qemu.ps1
```

At the monitor, try `help`, `meminfo`, `pwd`, `ls /`, `cat /README.txt`, or `fsinfo`.
Files are volatile and return to their initial contents after reboot.

<details>
<summary><strong>Build the physically tested Pi 5 header-console variant</strong></summary>

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -KeepBuildFiles
```

Generated whole-card image:

```text
build/rpi5-header/OurOS-Pi5-header-experimental-sd.img
```

| CP2102 connection | Pi 5 physical header pin |
| :--- | :--- |
| RXD | **8** · GPIO14 · Pi TX |
| TXD | **10** · GPIO15 · Pi RX |
| GND | **6** · Ground |

Use 3.3 V UART logic and leave adapter power pins disconnected. Power the Pi
through USB-C. Terminal: **115200 / 8N1 / no flow control**.

The current header build uses the firmware mapping captured on the tested board,
`0x1c00030000`. Other firmware mappings require separate verification. The default
build uses the small UART10 connector and has not been physically tested.

Build the current disk image locally. Flash it to the intended USB drive or
SD card after checking the target, since flashing replaces the drive contents.

[Full wiring and boot guide](docs/rpi5-header-uart.md) · [Disk-image guide](docs/disk-image.md)

</details>

<details>
<summary><strong>Run the available verification checks</strong></summary>

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/check-doc-sync.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-gdb.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-host.ps1 -HostCompiler <path-to-mingw64-gcc.exe>
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-fdt.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-memory.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-ramfs.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-storage.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-usb.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-wifi.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-usb-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1 -Handoff
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-rpi5-image.ps1 -Console header
```

Build the corresponding QEMU kernel or Pi image first. The additional host-side
DTB tests use MSYS2 GCC; see [the Windows guide](docs/windows.md) for prerequisites.
QEMU virt tests shared code and does not emulate the Pi 5's RP1 hardware.

</details>

## Three targets. Explicit boundaries.

| Target | CPU | Current state |
| :--- | :--- | :--- |
| **Raspberry Pi 5** | BCM2712 · Cortex-A76 · AArch64 | USB boot, serial shell, multicore EL0, v5 storage, and networking verified on the header-console build |
| **QEMU virt** | Cortex-A53 / Cortex-A76 | Shared kernel, storage, process, and SMP test suites exercised in emulation |
| **Raspberry Pi Zero 2 W** | BCM2710A1 · Cortex-A53 · 512 MB | Planned physical port; compiler probe only |

## The next frontier

### Passed on Raspberry Pi 5

- [x] USB boot to the serial shell with MMU protection, GICv2 timer IRQs, and protected EL0 programs.
- [x] Eight foreground slots, three supervised service slots, nested processes, named IPC, descriptor passing, and the `CORECHK.ELF` suite.
- [x] Seven-stage binary pipelines and four background jobs under the opt-in multicore shell, plus a four-CPU EL0 workload. [Multicore shell](proofs/pi5-core-smp-vm-dma-2026-11-27.txt) · [Four-CPU workload](proofs/pi5-four-cpu-el0-2026-11-28.txt)
- [x] Firmware placed the DTB at `0x02000000` and OurOS reached the EL0 shell. The layout allows a 31.5 MiB kernel span before the DTB window. [Pi capture](proofs/pi5-firmware-dtb-high-2026-11-29.txt)
- [x] Secondary-core bring-up, SGIs and peripheral SPIs, shared work queues, worker page leases, general user-mapping TLB shootdown, demand paging, and cached RP1 DMA diagnostics.
- [x] USB-backed v5 cold retention, v4 archive import and physical power-cut recovery on spare media, named-app lifecycle, and signed packages with dependencies.
- [x] WPA3 Wi-Fi and hotspot reconnect, wired DHCP activation, UDP and outbound TCP echo, pinned TLS 1.3 echo, and HTTPS package download.
- [x] Read-only microSD sector reads and USB boot-keyboard report detection. [microSD capture](proofs/pi5-microsd-tail-2026-11-24.txt) · [Keyboard capture](proofs/pi5-usb-keyboard-port-2026-11-24.txt)

### Open engineering work

- [ ] Enable and verify multicore scheduling for the default startup shell. The ordinary startup path currently uses the boot CPU.
- [ ] Verify standalone HDMI and USB keyboard input on the Pi, including reconnect. The display and keyboard paths have QEMU regression tests.
- [ ] Broaden kernel and driver concurrency, and extend IRQ affinity. Workers now serve six syscalls locally and share an exclusive-monitor allocator lock under the default cache profile.
- [ ] Verify wired Gigabit negotiation, routed TCP/UDP through the DHCP gateway, and DHCP rebinding and lease-loss cases on hardware. The TCP echo server already passed on a direct cable. [Pi capture](proofs/pi5-tcp-server-2026-11-29.txt)
- [ ] Verify the default write-back cache profile, FP/SIMD context switching (`FPCHK.ELF`) and the C library (`LIBCCHK.ELF`) on the Pi. [FP/SIMD and libc](docs/fpsimd-libc.md)
- [ ] Add a larger extent-backed storage format beside v5, with migration and power-cut tests on spare media. The `/boot` sector cache is the first block-cache step.
- [x] GitHub Actions workflow for documentation, host tests, and QEMU builds and checks.
- [ ] Continue remaining peripheral drivers and Pi Zero 2 W bring-up.

[Detailed roadmap](docs/remaining-os-roadmap.md) · [Hardware driver plan](docs/platform-driver-plan.md)

<details>
<summary><strong>Documentation, artwork and licensing</strong></summary>

- [Architecture and milestones](docs/architecture.md)
- [Native Windows workflow](docs/windows.md)
- [First kernel implementation](docs/first-kernel.md)
- [Pi board and firmware integration](docs/boards.md)
- [Hardware verification](docs/pi5-hardware-verification.md)
- [QEMU debugging and reliability tests](docs/debugging.md)
- [Memory subsystem and commands](docs/memory.md)
- [FP/SIMD, CPU feature flags and the C library](docs/fpsimd-libc.md)
- [Cache profiles and DMA pools](docs/cache-profile.md)
- [RAM root filesystem and commands](docs/ramfs.md)
- [Storage reads and the FAT32 mount](docs/storage.md)
- [USB pendrive roadmap and controller discovery](docs/usb.md)
- [Wi-Fi bring-up status](docs/wifi.md)
- [OS, CPU architectures and portability explained](docs/os-and-cpu-architectures.md)
- [Asset sources and regeneration](docs/assets/README.md)

Original OurOS source code is available under the MIT License. Vendor firmware,
the boot DTB, and third-party assets retain their upstream terms.
[License](LICENSE) · [Architecture and provenance](PROVENANCE.md)

The animated replay is an original illustration of captured output. Hardware
proof images in `proofs/` are the original user-supplied screenshots. Live commit,
star and language badges are supplied by Shields.io; core artwork is hosted in
this repository. GitHub renders this README as Markdown and images, with no
JavaScript required.

</details>

<p align="center"><sub>Built by <a href="https://github.com/TharunBabu-05">TharunBabu-05</a> · C / AArch64 / curiosity · Every milestone needs evidence.</sub></p>
