# OurOS

[![Verification workflow](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml/badge.svg)](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

OurOS is an operating system written in C and assembly. It has its
own kernel, device drivers, network stack, filesystems, shell, and application
runtime. On a Raspberry Pi 5 it boots from USB into a shell with persistent
storage and supports Ethernet, WPA3 Wi-Fi, and a directly connected USB
keyboard. QEMU also provides a graphical desktop and virtual hardware for
testing without a board.

[Try it in QEMU](#try-it-in-qemu) · [Boot on Raspberry Pi 5](#boot-on-raspberry-pi-5) · [What works today](#what-works-today) · [Current limits](#current-limits) · [Source map](#source-map) · [Contributing](#contributing-and-security)

<img src="docs/assets/hero.svg" width="100%" alt="OurOS AArch64 project banner with a Raspberry Pi 5 boot console" />

The same kernel sources also run in QEMU on two more architectures. RV64
boots through OpenSBI into the native shell and runs on both harts with
copy-on-write fork, shared libraries, writable OurFS v7 and HTTPS.
x86-64 starts four CPUs and boots the Ring 3 shell from VirtIO storage with
VirtIO Ethernet. [RV64 status](docs/riscv64.md) · [x86-64 status](docs/x86_64.md) · [Platform compatibility catalog](docs/compatibility-catalog.md)

## What works today

The build produces **174 userland ELF programs**. The kernel exposes
**143 syscall IDs (0–142)** and defaults to **8 foreground process slots and 3 supervised service slots**.
Process and service limits are configurable within available memory. [Application build](scripts/build-apps.ps1) · [Syscall ABI](include/user_abi.h) · [Process limits](include/process.h)

<!-- feature-summary:begin -->
- **works**: 13 features, 12 of them marked *needs re-check* until the next hardware capture.
- **partial**: 14 features.
- **probe-only**: 2 features.
- **unproven**: 2 features.

[Full feature table with scope, evidence and hardware freshness](docs/feature-status.md)
<!-- feature-summary:end -->

The kernel is modular and monolithic. Firmware hands control to the AArch64
entry code, the kernel runs at EL1, and applications run with user privileges
at EL0. Secondary CPUs can execute user code and handle selected syscalls
when enabled. The boot CPU still coordinates shared kernel state and most
drivers. [Architecture and decisions](docs/architecture.md#architecture-decisions) · [Boot source](arch/aarch64/boot/firmware.S) · [ELF loader](kernel/process/elf_app.c)

## Try it in QEMU

From native Windows PowerShell, clone the repository and install the pinned
portable AArch64 toolchain and QEMU. The tools are stored in the checkout’s
ignored `.dist/` directory. [Windows setup](docs/windows.md) · [Linux setup](docs/environment.md)

```powershell
git clone https://github.com/TharunBabu-05/custom_OS.git
cd custom_OS
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/setup-windows.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target virt
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/run-qemu.ps1
```

At the `>` kernel monitor, try `help`, `meminfo`, or `ls /`. Use Ctrl+C in
PowerShell to stop QEMU.

To run applications, extract the repository’s 128 MiB image and attach it as a
read-only boot disk. Changes you make in `/tmp` live in RAM.

```powershell
Expand-Archive -LiteralPath image_files/OurOS-Pi5-header-experimental-sd-extents-v5.zip -DestinationPath build/qemu-demo -Force
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/run-qemu.ps1 -StorageImage build/qemu-demo/OurOS-Pi5-header-experimental-sd-extents-v5.img
```

At the `>` prompt, enter `storageinit`, `irqinit`, `timerstart` and
`appshell`, one per line. At the `user:/$` prompt, try `run /boot/HELLO.ELF`,
`echo hello | cat` and `df /boot`, then `exit`.

## Boot on Raspberry Pi 5

The [Pi 5 header-console image ZIP](image_files/OurOS-Pi5-header-AB-network-recovery.zip)
contains a complete USB disk image with two FAT32 boot slots, an exchange
partition, and OurFS v7 `/data`. On December 14, 2026, a Pi 5 cold-booted
slot A from this image and verified USB storage, PAN, and EL0 I/O. Extract
the `.img` and flash it to a USB drive. Flashing replaces the drive’s
contents; compatible boot-file updates preserve `/data`.
[Release manifest](image_files/OurOS-Pi5-header-AB-network-recovery.manifest.json) · [Physical capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Other images and local builds](docs/disk-image.md#published-pi-5-images) · [Boot update and rollback](docs/boot-updates.md)

Connect a **3.3 V UART adapter** to the Pi header: adapter RXD to physical
pin **8**, adapter TXD to pin **10**, and ground to pin **6**. Leave the
adapter power wires disconnected. The serial settings are **115200 baud, 8N1,
no flow control**. Power the Pi through USB-C with the boot drive connected
and expect `user:/$`. [Header UART and wiring](docs/rpi5-header-uart.md)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Baud 115200
```

To use a USB keyboard without HDMI, plug it into a spare USB2 port on the
same RP1 host as the boot drive. From the monitor, run `usbports`,
`usbkbd auto`, then `usbkbd`. When it reports an active port, run `appshell`
and type on the Pi keyboard while watching the serial terminal.

<details>
<summary>View the recorded serial boot</summary>

![Illustrated replay of an OurOS serial boot](docs/assets/boot-replay.gif)

The animation illustrates a captured session. The original terminal output
is available in the [first boot screenshot](proofs/Screenshot%202026-11-08%20154352.png).

</details>

## Current limits

OurOS is an experimental system. Every physical result in this README comes
from one Raspberry Pi 5 with one 32 GB SanDisk USB drive and a 3.3 V UART
adapter. No other board has run OurOS, and the RV64, x86-64 and Pi Zero 2 W
targets run only in QEMU. No board is available right now, so features marked
*needs re-check* keep that mark until the next capture.

HDMI, microSD writes, NVMe, CSI/DSI cameras and V3D have not been verified on
hardware. The QEMU desktop, full-duplex HDA audio, VirtIO GPU, OurHV and
virtual PCIe/IOMMU paths have emulator coverage only. Software attestation
depends on trust in the running kernel, and published images run unsigned
programs. Update signing protects against network tampering, not against
someone at the UART monitor or with offline access to the boot drive.
[Security threat model](docs/security-threat-model.md) · [Detailed status](docs/os-status.md) · [Roadmap](docs/remaining-os-roadmap.md) · [Driver plan](docs/platform-driver-plan.md)

## Source map

| Start here | What you’ll find |
| --- | --- |
| [`arch/aarch64/`](arch/aarch64), [`boards/`](boards), [`boot/rpi5/`](boot/rpi5) | AArch64 boot and exception entry, board setup, and Pi firmware configuration |
| [`arch/riscv64/`](arch/riscv64), [`arch/x86_64/`](arch/x86_64) | QEMU boot, CPU and interrupt bring-up, and user-mode runtimes for RV64 and x86_64 |
| [`kernel/core/`](kernel/core), [`kernel/memory/`](kernel/memory), [`kernel/process/`](kernel/process), [`kernel/scheduler/`](kernel/scheduler) | Kernel monitor, allocation, virtual memory, ELF loading, syscalls, and scheduling |
| [`drivers/`](drivers) and [`drivers/platform/`](drivers/platform) | Interrupts, buses, display, storage, Ethernet, the RP1 peripheral hub, and firmware interfaces |
| [`filesystem/`](filesystem) and [`network/`](network) | Virtual filesystem, disk formats, packet processing, transports, and local sockets |
| [`lib/`](lib), [`user/runtime/`](user/runtime), [`user/applications/`](user/applications) | Freestanding libraries, application startup and syscall wrappers, shell, tools, and demos |
| [`scripts/`](scripts), [`tests/`](tests), [`proofs/`](proofs) | Build and image tooling, automated tests, and original hardware captures |

Every document is listed by category in the [documentation index](docs/README.md).

## Contributing and security

Tharun Babu created OurOS and maintains it. Anyone may read, use, fork and
change the code under the MIT license, and contributions are welcome. Start
with the [maintainer guide](docs/CONTRIBUTING.md) for the build, the checks and
the commit rules. Report vulnerabilities privately as described in
[SECURITY.md](SECURITY.md).

## License and provenance

The original OurOS source is MIT-licensed. Raspberry Pi firmware and
device-tree assets, radio firmware, and third-party assets retain their
upstream terms. [Maintainer](https://github.com/TharunBabu-05) · [License](LICENSE) · [Provenance and external assets](PROVENANCE.md)
