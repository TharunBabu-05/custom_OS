# OurOS

[![Verification workflow](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml/badge.svg)](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

OurOS is an operating system written in C and AArch64 assembly. It has its
own kernel, device drivers, network stack, filesystems, shell, and application
runtime. It boots on a Raspberry Pi 5 and also runs on QEMU,
where you can try it without a board.

[Try it in QEMU](#try-it-in-qemu) · [Boot on Raspberry Pi 5](#boot-on-raspberry-pi-5) · [What works today](#what-works-today) · [Verification](#verification) · [Source map](#source-map)

<img src="docs/assets/hero.svg" width="100%" alt="OurOS AArch64 project banner with a Raspberry Pi 5 boot console" />

## What works today

The build produces **158 userland ELF programs**. The kernel exposes
**138 syscall IDs (0–137)** and defaults to **8 foreground process slots and 3 supervised service slots**.
Process and service limits are configurable within available memory. [Application build](scripts/build-apps.ps1) · [Syscall ABI](include/user_abi.h) · [Process limits](include/process.h)

| Area | What OurOS includes |
| --- | --- |
| **Processes and memory** | Protected applications, threads, inter-process communication with descriptor passing, signals, blocking I/O, and timers. The kernel supports four-CPU user scheduling, copy-on-write, demand paging, and swap. [Core and multicore memory](docs/core-vm-smp.md) · [Scheduler](docs/realtime-scheduler.md) · [User memory](docs/user-memory.md) |
| **Shell and development** | Interactive job control, seven-stage pipelines, scripting, four virtual consoles, and a full-screen editor. On-device tools include an AArch64 assembler, an integer C-subset compiler, a linker and archiver, a debugger, and a WebAssembly interpreter. [Shell and native tools](docs/shell-workflows.md) |
| **Storage and software distribution** | RAMFS, FAT32, and persistent OurFS volumes. Additional paths include v6 extent storage, encrypted `/data`, file watching, reflinks, NVMe RAID, read-only ISO-9660, userspace mounts, and content-addressed backups. Apps can be installed, upgraded, or rolled back using signed packages. [Filesystems](docs/filesystem-namespaces.md) · [Storage and apps](docs/storage-apps.md) · [Storage tests](scripts/test-enterprise-qemu.py) |
| **Networking** | RP1 Ethernet and Wi-Fi support on the Pi, and VirtIO Ethernet in QEMU. The stack includes IPv4 and IPv6, TCP and UDP, wired DHCP, DNS, TLS 1.3, HTTPS, SSH, and a stateful firewall. QEMU also exercises encrypted tunnels, service discovery, and a small Raft prototype. [TCP and QEMU networking](docs/tcp-sockets.md) · [Distributed services](docs/distributed-networking.md) |
| **Desktop and sound** | A QEMU desktop with movable terminal windows, a file browser, clipboard, image viewer, and software 3D. Intel HDA playback uses a multi-client mixer, with a synthesizer and IMA ADPCM support. [Desktop and audio](docs/hdmi-framebuffer.md#qemu-desktop-and-audio) |
| **Isolation and virtualization** | PID and mount namespaces, local network isolation, CPU and memory quotas, and syscall filters. The OurHV prototype runs multiple guests in QEMU with virtual disks, consoles, and checkpoints. [Isolation and OurHV](docs/isolation-runtime.md) |
| **Platform and integrity** | QEMU supports direct device-tree and UEFI/ACPI boot, PCIe and MSI-X, SMMUv3 DMA isolation, and VirtIO entropy and ballooning. OurOS also includes measured boot, opt-in signature enforcement for executables and libraries, a kernel keyring, a persistent audit log, and ARM crypto acceleration. [QEMU platform](docs/qemu-platform.md) · [Boot integrity](docs/integrity.md) |

The kernel is modular and monolithic. Firmware hands control to the AArch64
entry code, the kernel runs at EL1, and applications run with user privileges
at EL0. Secondary CPUs can execute user code and handle selected syscalls
when enabled. The boot CPU still coordinates shared kernel state and most
drivers. [Architecture](docs/architecture.md) · [Boot source](arch/aarch64/boot/firmware.S) · [ELF loader](kernel/process/elf_app.c)

Developer tools include PTY sessions with split panes, an offline AArch64 core
analyzer, syscall tracing, and Ethernet capture that Wireshark can read.
The CI cluster runner checks the tools and network services on socket-linked
QEMU guests. [Developer tools](docs/developer-observability.md)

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
Flashing replaces the selected drive’s contents. For an existing OurOS
installation, the boot update workflow preserves `/data`. [Disk image guide](docs/disk-image.md) · [Boot update and rollback](docs/boot-updates-tharun_verified.md)

Connect a **3.3 V UART adapter** to the Pi header. Connect adapter RXD to
physical pin **8**, adapter TXD to pin **10**, and ground to pin **6**.
Leave the adapter power wires disconnected. The serial settings are
**115200 baud, 8N1, no flow control**. Power the Pi through USB-C with
the boot drive connected. Expect `user:/$`. Run `df` to inspect the
mounts, or `exit` to return to the kernel monitor. [Header UART and wiring](docs/rpi5-header-uart.md)

Build the same image profile locally with PowerShell.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -KeepBuildFiles
```

The raw image is `build/rpi5-header/OurOS-Pi5-header-experimental-sd-extents-v5.img`.
The image builder also writes and verifies the ZIP in `image_files/`.

## Verification

### Raspberry Pi 5 hardware

| Physical test | Recorded result |
| --- | --- |
| Boot and user programs | The Pi entered at EL2, ran the kernel at EL1, and passed user-mode IPC, shared memory, and fault-cleanup checks. [Core OS capture](proofs/pi5-core-os-2026-11-24.txt) · [Boot capture index](proofs/README.md) |
| Multicore and DMA | All four CPUs ran EL0 code concurrently. Separate checks passed TLB invalidation, demand paging, and cache-maintained RP1 DMA. [Four-CPU capture](proofs/pi5-four-cpu-el0-2026-11-28.txt) · [Memory and DMA](proofs/pi5-core-smp-vm-dma-2026-11-27.txt) |
| Persistent data and apps | A spare drive imported v4 data into v5, recovered the last committed state after a power cut, and accepted a new write. [Power-cut capture](proofs/pi5-storage-migration-power-cut-2026-11-27.txt) · [Application lifecycle](proofs/pi5-storage-apps-2026-11-24.txt) |
| Networking | Direct-cable DHCP and Ethernet TCP/UDP passed on the tested **100 Mbps** link. Wi-Fi captures record DNS, hotspot reconnection, and an HTTPS package download. [Wired DHCP](proofs/pi5-wired-dhcp-bound-2026-11-27.txt) · [TCP/UDP](proofs/pi5-gem-tx-ring-2026-11-27.txt) · [Wi-Fi reconnect](proofs/pi5-hotspot-reconnect-2026-11-22.txt) · [HTTPS download](proofs/pi5-package-download-2026-11-22.txt) |

<details>
<summary>View the recorded serial boot</summary>

![Illustrated replay of an OurOS serial boot](docs/assets/boot-replay.gif)

The animation illustrates a captured session. The original terminal output
is available in the [first boot screenshot](proofs/Screenshot%202026-11-08%20154352.png).

</details>

### QEMU and host tests

Automated checks cover UEFI/ACPI boot, PCIe interrupt routing, DMA isolation, balloon
inflation and deflation, signed ELF loading, keyring-backed SSH and TLS,
ARM crypto vectors, and audit verification after reboot. Other suites cover
scheduling, experimental v6 storage, the desktop, and native tools.
[Platform suite](scripts/test-qemu-platform.py) · [Security suite](scripts/test-qemu-security.py) · [CI workflow](.github/workflows/verify.yml)

Run the basic boot and platform checks from the repository root after setup.
The platform suite uses Python.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-platform.py
```

## Current limits

OurOS is an experimental system. The current packaged build has passed image
verification. Physical Pi captures apply to the features and builds recorded
in those captures. The QEMU desktop, OurHV, and virtual PCIe/IOMMU paths have
emulator coverage. The Pi Zero 2 W target is currently a toolchain probe.
Further hardware work includes physical validation of newer features,
broader driver concurrency, and interrupted-write testing of v6 storage.
The software attestation interface depends on trust in the running kernel.
[Detailed status](docs/os-status.md) · [Roadmap](docs/remaining-os-roadmap.md) · [Driver plan](docs/platform-driver-plan.md)

## Source map

| Start here | What you’ll find |
| --- | --- |
| [`arch/aarch64/`](arch/aarch64/), [`boards/`](boards/), [`boot/rpi5/`](boot/rpi5/) | AArch64 boot and exception entry, board setup, and Pi firmware configuration |
| [`kernel/core/`](kernel/core/), [`kernel/memory/`](kernel/memory/), [`kernel/process/`](kernel/process/), [`kernel/scheduler/`](kernel/scheduler/) | Kernel monitor, allocation, virtual memory, ELF loading, syscalls, and scheduling |
| [`drivers/`](drivers/) and [`drivers/platform/`](drivers/platform/) | Interrupts, buses, display, storage, Ethernet, the RP1 peripheral hub, and firmware interfaces |
| [`filesystem/`](filesystem/) and [`network/`](network/) | Virtual filesystem, disk formats, packet processing, transports, and local sockets |
| [`lib/`](lib/), [`user/runtime/`](user/runtime/), [`user/applications/`](user/applications/) | Freestanding libraries, application startup and syscall wrappers, shell, tools, and demos |
| [`scripts/`](scripts/), [`tests/`](tests/), [`proofs/`](proofs/) | Build and image tooling, automated tests, and original hardware captures |

## License and provenance

Tharun Babu maintains OurOS. The original OurOS source is MIT-licensed.
Raspberry Pi firmware and device-tree assets, radio firmware, and third-party
assets retain their upstream terms. [Maintainer](https://github.com/TharunBabu-05) · [License](LICENSE) · [Provenance and external assets](PROVENANCE.md)
