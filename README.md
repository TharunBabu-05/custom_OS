# OurOS

[![Verification workflow](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml/badge.svg)](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

OurOS is an operating system written in C and assembly. It has its
own kernel, device drivers, network stack, filesystems, shell, and application
runtime. On a Raspberry Pi 5 it boots from USB into a shell with persistent
storage and supports Ethernet, WPA3 Wi-Fi, and a directly connected USB
keyboard. QEMU also provides a graphical desktop and virtual hardware for
testing without a board.

[Try it in QEMU](#try-it-in-qemu) · [Boot on Raspberry Pi 5](#boot-on-raspberry-pi-5) · [What works today](#what-works-today) · [Verification](#verification) · [Source map](#source-map)

<img src="docs/assets/hero.svg" width="100%" alt="OurOS AArch64 project banner with a Raspberry Pi 5 boot console" />

The QEMU RV64 target boots through OpenSBI and loads the native OurOS
shell from a VirtIO FAT32 disk. It uses the shared buddy allocator, slab
heap, RAMFS, FAT32 driver, and ELF parser. Foreground children and pipeline
stages can run on both harts. QEMU tests cover copy-on-write fork, randomized
PIE placement, shared `libuos.so`, writable OurFS v7 with journal replay,
interrupt-driven TCP waits, and HTTPS with certificate hostname verification.
[RV64 boot and status](docs/riscv64.md)

The QEMU x86_64 prototype starts four CPUs, handles APIC and UART interrupts,
and boots the native Ring 3 shell from VirtIO FAT32 storage. QEMU also verifies
VirtIO Ethernet ARP and ICMP echo.
[x86_64 boot and status](docs/x86_64.md)

## What works today

Experimental OurFS v7 supports opt-in writes on checked volumes, including
multi-level indexed extent trees, dynamic inode table growth, file reflinks,
multi-transaction directory snapshots, journal replay, `fsck-v7`/`datarepair`
recovery, and SHA-256 verification of data blocks. QEMU verifies clone,
snapshot, expansion, and repair recovery after reboot. The Pi image ships with v5 `/data`.
[OurFS v7 format and recovery](docs/ourfs-v7.md)

The experimental OurGUI compositor manages EL0 windows over local sockets.
Its clients share RGB565 surfaces and use a compositor clipboard.
QEMU can display a PTY terminal, a file browser, and an image viewer.
The native C compiler supports basic unions and up to 32 KiB stack frames.

AArch64 release builds enable compiler stack canaries and enable hardware
PAN on supported CPUs. Kernel usercopy keeps using checked, privileged
aliases. The debugger can display ELF function symbols and arm a
one-shot EL0 write watchpoint. The Windows UART runner can apply a
verified boot update and collect a fresh Pi acceptance transcript.

The build produces **167 userland ELF programs**. The kernel exposes
**142 syscall IDs (0–141)** and defaults to **8 foreground process slots and 3 supervised service slots**.
Process and service limits are configurable within available memory. [Application build](scripts/build-apps.ps1) · [Syscall ABI](include/user_abi.h) · [Process limits](include/process.h)

| Area | What OurOS includes |
| --- | --- |
| **Processes and scheduling** | Protected EL0 processes, nested process trees, supervised services, copy-on-write fork, and threads with independent stacks, TLS, and FP/SIMD state. Four-core scheduling includes affinity, CPU sets, load balancing, guarded EL1 preemption, priority inheritance, and an EDF class. [Core and multicore](docs/core-vm-smp.md) · [Scheduling](docs/realtime-scheduler.md) |
| **IPC and timers** | Named IPC, Unix stream and datagram sockets, descriptor passing, shared memory, futex-style waits, and a common descriptor polling interface. Blocking I/O, signals and signal handlers, PTYs, and timer objects with microsecond deadlines. [Process control](docs/process-control.md) · [Readiness](docs/socket-readiness.md) · [Timers](docs/user-timers.md) |
| **Memory** | Buddy allocation, per-CPU page magazines, dynamic slab and virtually contiguous kernel allocation. Demand-zero pages, stack growth, file-backed mappings, `mmap`/`munmap`/`mprotect`, shared ELF pages, ASIDs, TLB invalidation, and 2 MiB mappings. Reclaim includes compaction, compressed RAM swap, disk swap, and an OOM reaper. Debug builds add shadow poisoning, stack canaries, and guarded frees. [User memory](docs/user-memory.md) · [Kernel heap](docs/kernel-heap.md) · [Memory tests](scripts/test-qemu-memory.py) |
| **Shell and terminal** | Seven-stage pipelines, redirection, job control, history and completion, shell expansion, four virtual consoles, and a full-screen editor with tabs and incremental search. USB keyboard input can drive the Pi shell while UART shows its output. `umux` provides two detachable PTY panes with scrollback search. [Shell workflows](docs/shell-workflows.md) · [Terminal multiplexer](docs/developer-observability.md#split-terminal-sessions) |
| **Executable runtime and native tools** | Multi-segment ELF64, PIE and ASLR, dynamic linking and shared libc, with buffered stdio, time, math, regex, and a POSIX compatibility layer. On-device assembler, C-subset compiler, static linker, archiver, parallel build runner, on-device SDK, content-addressed version control, diff and patch, B+Tree database, Forth, Mini-Script bytecode VM, WebAssembly interpreter, dual-pane file manager, and debugger. [Runtime](docs/fpsimd-libc.md) · [Native tools](docs/shell-workflows.md) · [Toolchain tests](scripts/test-toolchain-qemu.py) |
| **Filesystems and apps** | RAMFS, read-only FAT32 at `/boot`, opt-in writable FAT32 at `/exchange`, live `/proc` and `/dev`, links and permissions, boot overlays, file watches, and advisory locks. OurFS v5 persists files on Pi USB media. Experimental v6 and OurFS v7 add larger extent volumes, SHA-256 checked extent trees, redo journals, reflinks, persistent UID/GID/mode isolation, and optional AES-XTS encryption. ISO-9660/Rock Ridge, FUSE-style mounts, gzip and LZ4, incremental deduplicated backups, signed multi-file packages, catalog refresh, signer rotation, and spare-drive A/B OS install/recovery (`osctl`) are available. [Filesystems](docs/filesystem-namespaces.md) · [Storage and apps](docs/storage-apps.md) · [Storage tests](scripts/test-enterprise-qemu.py) |
| **Networking and services** | Pi RP1 Ethernet and BCM43455 Wi-Fi with WPA3-Personal, plus QEMU VirtIO networking. ARP, ICMP, DHCP, TLS 1.3, SSH, DNS with TTL caching and DoH, SNTP, and a stateful firewall. TCP supports NewReno, optional CUBIC, SACK, and window scaling. The monitor can select 128 KiB socket queues for new connections. Plain HTTP static responses can transfer file data directly into the kernel TCP send queue. The userland includes a text browser, streaming JSON filter and TLS WebSocket chat. QEMU exercises IPv6/NDP/SLAAC and DHCPv6, mDNS, encrypted tunnels, a three-node Raft prototype, and HTTP/HTTPS with WebSockets and sandboxed CGI. [TCP](docs/tcp-sockets.md) · [Wi-Fi](docs/background-networking.md) · [Distributed services](docs/distributed-networking.md) |
| **Display, input and audio** | The framebuffer desktop provides resizable PTY windows, a file browser, clipboard, system widgets, a BMP/PNG viewer, and software 3D. It accepts firmware framebuffers and QEMU ramfb. QEMU tests cover simultaneous USB storage, keyboard, and mouse behind one hub, mouse reconnect, and `umux` pane selection. Emulated Intel HDA supports a shared PCM mixer, IMA ADPCM, and polyphonic synthesis. [Display and audio](docs/hdmi-framebuffer.md) |
| **Isolation and virtualization** | UID/GID credentials, capabilities, PID and mount namespaces, local network isolation, hierarchical CPU and memory limits, and inherited syscall filters. OurHV on QEMU provides multiple bounded guests with up to two vCPUs each, virtual interrupts and timers, virtual disks and consoles, checkpoints, and page deduplication. Read-only VirtIO 9P shares and NVMe RAID are also available in QEMU. [Isolation and OurHV](docs/isolation-runtime.md) · [RAID tests](scripts/test-enterprise-qemu.py) |
| **Platforms and integrity** | Pi firmware and RP1 drivers cover USB, GPIO diagnostics/IRQs (`/dev/gpio`), UART/Bluetooth H4 HCI (`bt_hci`), `I2C`/`SPI`/`PWM` buses, Ethernet, SDHCI read/write/flush, external PCIe NVMe, watchdog control, and RTC. QEMU provides FDT and UEFI/ACPI boot, PCIe/MSI-X, SMMUv3 isolation, PL061 GPIO IRQs, `sdhci-pci`, `sbsa-gwdt`, and VirtIO RNG and ballooning. The kernel includes measured boot, opt-in signed executable and library enforcement, a scoped keyring, a hash-chained audit log, and ARM crypto acceleration. [Pi drivers](docs/platform-driver-plan.md) · [QEMU platform](docs/qemu-platform.md) · [Boot integrity](docs/integrity.md) |
| **Diagnostics and testing** | On-device `udbg`, `ucrash`, `ustrace`, and `upcap` provide debugging, core inspection, syscall tracing, and PCAP capture. The kernel has a Perfetto-compatible flight recorder, live `flightview` summaries, and verified probe programs. The repository includes QEMU GDB, syscall and storage fault tests, concurrency models, performance benchmarks, and independent build hash checks. [Developer tools](docs/developer-observability.md) · [Tracing and tests](docs/tracing-verification.md) |

The kernel is modular and monolithic. Firmware hands control to the AArch64
entry code, the kernel runs at EL1, and applications run with user privileges
at EL0. Secondary CPUs can execute user code and handle selected syscalls
when enabled. The boot CPU still coordinates shared kernel state and most
drivers. [Architecture](docs/architecture.md) · [Boot source](arch/aarch64/boot/firmware.S) · [ELF loader](kernel/process/elf_app.c)

## Try it in QEMU

From native Windows PowerShell, clone the repository and install the pinned
portable AArch64 toolchain and QEMU. The tools are stored in the checkout’s
ignored `.dist/` directory. [Windows setup](docs/windows.md)

```powershell
git clone https://github.com/TharunBabu-05/custom_OS.git
cd custom_OS
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/setup-windows.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target virt
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/run-qemu.ps1
```

At the `>` kernel monitor, try `help`, `meminfo`, or `ls /`. Use Ctrl+C in
PowerShell to stop QEMU.

### Run an application in QEMU

Extract the repository’s 128 MiB image and attach it to the emulator as a
read-only boot disk. This quick start mounts `/boot`. Changes you make in
`/tmp` live in RAM.

```powershell
Expand-Archive -LiteralPath image_files/OurOS-Pi5-header-experimental-sd-extents-v5.zip -DestinationPath build/qemu-demo -Force
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/run-qemu.ps1 -StorageImage build/qemu-demo/OurOS-Pi5-header-experimental-sd-extents-v5.img
```

At the OurOS `>` prompt, enter one command per line.

```text
storageinit
irqinit
timerstart
appshell
```

At the `user:/$` shell prompt, try a bundled application and a text pipeline.

```text
run /boot/HELLO.ELF
echo hello | cat
df /boot
exit
```

## Boot on Raspberry Pi 5

The [Pi 5 header-console image ZIP](image_files/OurOS-Pi5-header-experimental-sd-extents-v5.zip)
contains a complete disk image with a FAT32 boot partition and a v5
`/data` partition. Extract the `.img` and flash it to a spare USB drive.
Flashing replaces the selected drive’s contents. Compatible boot-file
updates preserve `/data`. The standard updater still needs expanded bundle
support for the full current set of apps and symbol files. [Disk image guide](docs/disk-image.md) · [Boot update and rollback](docs/boot-updates-tharun_verified.md)

Connect a **3.3 V UART adapter** to the Pi header. Connect adapter RXD to
physical pin **8**, adapter TXD to pin **10**, and ground to pin **6**.
Leave the adapter power wires disconnected. The serial settings are
**115200 baud, 8N1, no flow control**. Power the Pi through USB-C with
the boot drive connected. Expect `user:/$`. Run `df` to inspect the
mounts, or `exit` to return to the kernel monitor. [Header UART and wiring](docs/rpi5-header-uart.md)

On Windows, open the serial console with this command. Substitute the adapter’s
actual COM port when needed.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Baud 115200
```

To use a USB keyboard without HDMI, plug it directly into a spare USB2 port on
the same RP1 host as the boot drive. From the monitor, run `usbports`,
`usbkbd auto`, then `usbkbd`. When it reports an active port, run `appshell`
and type on the Pi keyboard while watching the serial terminal.

Build the release image profile locally with PowerShell.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -CrashSymbols -CompressBootAssets -KeepBuildFiles
```

The raw image is `build/rpi5-header/OurOS-Pi5-header-experimental-sd-extents-v5.img`.
The image builder also writes and verifies the ZIP in `image_files/`.

The [experimental A/B image](image_files/OurOS-Pi5-header-AB.zip) adds
`OUROSA` for the normal boot, `OUROSB` for the firmware trial boot and
recovery monitor, and a separate FAT32 `/exchange` partition. Both boot
slots use the same `/data` partition. This earlier archive has host
verification.

The [Pi 5 release acceptance ZIP](image_files/OurOS-Pi5-header-release-acceptance.zip)
contains the current A/B kernel in both slots, initialized installer state,
a checked v7 volume, and signed test bundles. Its signed commit and fallback
passed QEMU.
[Acceptance procedure and SHA-256 hashes](docs/rpi5-release-acceptance.md)

The [full-distribution acceptance ZIP](image_files/OurOS-Pi5-header-distribution-health.zip)
includes application and kernel debug symbols, checked v7 storage, and the
opt-in signed trial health check. On December 12, 2026, a physical Pi 5
committed a signed B trial and returned to B after a watchdog reset in an
uncommitted A trial. The v7 integrity check and sentinel passed at every
checkpoint. A subsequent cold boot retained slot B and passed USB read,
PAN, process isolation, and fork checks. [Pi 5 A/B transcript](proofs/pi5-release-acceptance-2026-12-12.txt) · [Slot B cold-boot transcript](proofs/pi5-slot-b-cold-boot-2026-12-12.txt)

The Pi 5 also verified both outcomes of the automatic trial health check.
A signed trial with an invalid `HELLO.ELF` returned to known-good slot B.
The healthy trial committed slot A automatically and booted it again with
`tryboot=0`. All four v7 integrity checks and `/data` sentinel reads passed.
[Automatic trial health transcript](proofs/pi5-automatic-trial-health-2026-12-12.txt)

The cross-architecture acceptance suite checks the shell, exec, fork,
pipelines, and persistence on AArch64, RV64, and x86_64. The x86_64 QEMU
suite also verifies seven-stage streaming and pipeline file redirection.
[x86_64 build and verification](docs/x86_64.md)

## Verification

### Raspberry Pi 5 hardware

The December 5, 2026 session exercised the v5 header-console release from
commit `b6d669b` on a physical Pi 5 with a 32 GB SanDisk USB pendrive. The
published disk image is 128 MiB, including a 1 MiB v5 `/data` partition. Local
checks verified the bundled boot files and reproduced the release ZIP
byte for byte. [Latest Pi captures](proofs/pi5-hardware-acceptance-2026-12-05.txt)

| Physical test | December 5 result |
| --- | --- |
| Boot, kernel and multicore | Firmware loaded the relocated DTB, the kernel entered EL1, and the shell opened. Four EL0 programs ran concurrently with `measured_peak=4`. SGIs, SMP remapping, page magazines, heap and compaction tests, guarded EL1 preemption, timer and peripheral IRQs, and cached RP1 DMA passed. |
| Processes and runtime | Tests passed for threads and mutexes, fork, local sockets and descriptor passing, unified polling, sparse and shared file mappings, huge pages, larger ELF images, PIE, shared libc, POSIX signals, resource quotas, syscall filters, and namespaces. |
| USB, filesystems and persistence | USB ring reuse and batched reads passed. A cold boot retained the database value and the audit chain. ISO reading, ZIP-backed FUSE, overlay copy-up, file watches and locks, and backup and restore passed. The final USB read check matched the earlier checksum and both v5 banks were valid. |
| Terminal and developer tools | The physical USB keyboard typed into the EL0 shell and worked after reconnecting, with the output visible on UART. The editor, PTYs, `umux` splits and reattachment, scrollback search, `ustrace` sleep timing, saved-core analysis, and flight trace export passed. A later keyboard status check showed `waiting`. |
| Integrity and native tools | Measured boot replay, ARM crypto checks, keyring, audit verification, native assembly and C linking, and Wasm passed. The Pi built and signed a two-release package, and its on-disk hash matched the builder output. |
| Wired Ethernet and Wi-Fi | The Pi echoed 18 bytes over a direct **100 Mbps** link. The host decoded all 11 Ethernet packets captured by the Pi with zero queue drops. Wi-Fi firmware readback, WPA3 association, DHCP, and **3/3** gateway echo replies passed. |

Earlier physical captures cover [v4-to-v5 import and interrupted-write recovery](proofs/pi5-storage-migration-power-cut-2026-11-27.txt),
[application install, upgrade, rollback, and uninstall](proofs/pi5-storage-apps-2026-11-24.txt),
[wired DHCP](proofs/pi5-wired-dhcp-bound-2026-11-27.txt),
[Wi-Fi DNS and disconnect](proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt),
[hotspot reconnect](proofs/pi5-hotspot-reconnect-2026-11-22.txt),
[HTTPS package download](proofs/pi5-package-download-2026-11-22.txt),
and [read-only microSD access](proofs/pi5-microsd-tail-2026-11-24.txt).
The [capture index](proofs/README.md) lists the earlier sessions.

<details>
<summary>View the recorded serial boot</summary>

![Illustrated replay of an OurOS serial boot](docs/assets/boot-replay.gif)

The animation illustrates a captured session. The original terminal output
is available in the [first boot screenshot](proofs/Screenshot%202026-11-08%20154352.png).

</details>

### QEMU and host tests

| Test area | Coverage |
| --- | --- |
| **Platform and guests** | UEFI/ACPI boot, PCIe/MSI-X, SMMUv3 DMA isolation, RNG and ballooning, OurHV guest devices and restore, and QEMU desktop and audio. [Platform](scripts/test-qemu-platform.py) · [OurHV](scripts/test-ourhv-qemu.py) · [Devices](scripts/test-qemu-devices.py) |
| **Storage and kernel** | v6 legacy import, sparse multi-GiB images, checkpoint and interruption recovery, deferred writes, RAID failover, OOM recovery in a memory-limited guest, and real-time scheduling. [v6 writes](scripts/test-data-v6-writes.ps1) · [Storage and media](scripts/test-enterprise-qemu.py) · [Scheduling](scripts/test-qemu-scheduler.py) |
| **Security and cluster** | Signed ELF acceptance and rejection checks, audit verification, SSH/HTTP/TLS, packet capture, IPv6, encrypted tunnel recovery after packet loss, and three-node Raft failover and checkpoint restore. [Security](scripts/test-qemu-security.py) · [Cluster](scripts/test-cluster.ps1) |
| **Build and diagnostics** | GCC and Clang/LLD builds, Clang host sanitizers, deterministic syscall and concurrency checks, trace exports, performance benchmarks, and independent image, ELF, and kernel build hashes. [Host tests](scripts/test-host.ps1) · [Diagnostics](scripts/test-qemu-diagnostics.py) · [Reproducibility](scripts/test-reproducible.ps1) |

The GitHub Actions workflow runs selected Windows, QEMU, reproducibility, and
sanitizer checks and publishes cluster logs, a sample PCAP, traces and benchmark
results. The badge at the top reports hosted CI status. [Workflow](.github/workflows/verify.yml)

Run the basic boot and platform checks from the repository root after setup.
The platform suite uses Python.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-platform.py
```

## Current limits

OurOS is an experimental system. Hardware results apply to the board, media,
and builds recorded in the captures. The December session used UART and a
USB keyboard. HDMI and microSD were unavailable for that session. The physical
v6 interrupted-write test still needs a dedicated spare drive. The QEMU
desktop, full-duplex HDA audio, VirtIO GPU 2D, OurHV, and virtual PCIe/IOMMU paths have emulator coverage. The Pi
Zero 2 W (`rpi_zero2w`) target boots in QEMU `-M raspi3b` with MMU, heap, BCM2836 local timer IRQs, and Arasan SDHCI FAT32 storage; physical Pi Zero 2 W and Pi 5 CSI/DSI/V3D hardware remain unverified. Software attestation depends on
trust in the running kernel.
[Detailed status](docs/os-status.md) · [Implementation batches](docs/implementation-batches.md) · [Roadmap](docs/remaining-os-roadmap.md) · [Driver plan](docs/platform-driver-plan.md)

## Source map

| Start here | What you’ll find |
| --- | --- |
| [`arch/aarch64/`](arch/aarch64/), [`boards/`](boards/), [`boot/rpi5/`](boot/rpi5/) | AArch64 boot and exception entry, board setup, and Pi firmware configuration |
| [`arch/riscv64/`](arch/riscv64/), [`arch/x86_64/`](arch/x86_64/) | QEMU boot, CPU and interrupt bring-up, and user-mode runtimes for RV64 and x86_64 |
| [`kernel/core/`](kernel/core/), [`kernel/memory/`](kernel/memory/), [`kernel/process/`](kernel/process/), [`kernel/scheduler/`](kernel/scheduler/) | Kernel monitor, allocation, virtual memory, ELF loading, syscalls, and scheduling |
| [`drivers/`](drivers/) and [`drivers/platform/`](drivers/platform/) | Interrupts, buses, display, storage, Ethernet, the RP1 peripheral hub, and firmware interfaces |
| [`filesystem/`](filesystem/) and [`network/`](network/) | Virtual filesystem, disk formats, packet processing, transports, and local sockets |
| [`lib/`](lib/), [`user/runtime/`](user/runtime/), [`user/applications/`](user/applications/) | Freestanding libraries, application startup and syscall wrappers, shell, tools, and demos |
| [`scripts/`](scripts/), [`tests/`](tests/), [`proofs/`](proofs/) | Build and image tooling, automated tests, and original hardware captures |

## License and provenance

Tharun Babu maintains OurOS. The original OurOS source is MIT-licensed.
Raspberry Pi firmware and device-tree assets, radio firmware, and third-party
assets retain their upstream terms. [Maintainer](https://github.com/TharunBabu-05) · [License](LICENSE) · [Provenance and external assets](PROVENANCE.md)
