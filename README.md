# OurOS

[![Verification workflow](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml/badge.svg)](https://github.com/TharunBabu-05/custom_OS/actions/workflows/verify.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

OurOS is an operating system written in C and assembly. It has its
own kernel, device drivers, network stack, filesystems, shell, and application
runtime. On a Raspberry Pi 5 it boots from USB into a shell with persistent
storage and supports Ethernet, WPA3 Wi-Fi, and a directly connected USB
keyboard. QEMU also provides a graphical desktop and virtual hardware for
testing without a board.

[Platform compatibility catalog](docs/compatibility-catalog.md)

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

The build produces **169 userland ELF programs**. The kernel exposes
**143 syscall IDs (0–142)** and defaults to **8 foreground process slots and 3 supervised service slots**.
Process and service limits are configurable within available memory. [Application build](scripts/build-apps.ps1) · [Syscall ABI](include/user_abi.h) · [Process limits](include/process.h)

<!-- feature-status:begin -->
Maturity describes the scope in each row. A QEMU result covers the emulator setup shown. Hardware check gives the build commit of the newest physical capture and how many files that feature depends on have changed since; a changed count means today's code has not been run on hardware. A C file whose only changes are layout (formatting, with the same C tokens) is not counted. [Status source](docs/feature-status.yml) · [Pi 5 capture matrix](proofs/README.md#capture-verification-matrix)

- **works**. The stated scope has a passing physical or emulated result.
- **partial**. Part of the feature works and the row names the remaining gap.
- **probe-only**. Evidence covers discovery, preflight, or diagnostics.
- **unproven**. The requested end-to-end result lacks a passing record.
- **works** (needs re-check). The result held on hardware, but covered files changed since, or the capture's build commit is uncommitted, unrecorded or missing. It is expected to hold until a new capture confirms it.

| Feature | Maturity | Verified scope or current gap | Evidence | Hardware check |
| --- | --- | --- | --- | --- |
| Pi 5 USB boot and UART | **works** (needs re-check) | The header-console profile boots from USB2 BOT into the EL0 shell at 115200 baud. The network-recovery image cold-booted from slot A with the firmware partition, mounted boot slot and kernel hash matching. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](proofs/pi5-slot-b-cold-boot-2026-12-12.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **6 covered files changed since** |
| Signed A/B updates and watchdog rollback | **works** (needs re-check) | The Pi committed signed slot B, booted it normally, and returned to it after watchdog reset of an uncommitted slot A trial on the preview candidate. The kernel and OurFS sentinel matched after recovery, and the existing account and file survived. | [Pi 5 preview UART excerpts](proofs/pi5-preview-uart-2026-12-19.txt) · [Pi 5 transcript](proofs/pi5-release-acceptance-2026-12-12.txt) | `f385bb7` 2026-12-19; **2 covered files changed since** |
| Automatic trial health gate | **works** (needs re-check) | A broken signed trial returned to B. A healthy signed trial committed A, which subsequently booted in ordinary mode. | [Pi 5 transcript](proofs/pi5-automatic-trial-health-2026-12-12.txt) | 2026-12-12; build commit not recorded |
| RISC-V 64 | **partial** | QEMU boots the RV64 shell and checks dual-hart execution, CoW fork, shared libraries, TCP waits, HTTPS, and v7 storage. Full AArch64 feature parity is open. | [RV64 QEMU results](docs/riscv64.md) | None (QEMU or host only) |
| x86_64 | **partial** | QEMU checks Multiboot and UEFI, Ring 3 fork/exec, AP scheduling, streaming pipelines, Ethernet, and v7 storage. Full AArch64 feature parity is open. | [x86_64 QEMU results](docs/x86_64.md) | None (QEMU or host only) |
| EL0 processes and IPC | **works** (needs re-check) | Physical checks covered threads, mutexes, local sockets, signals and namespaces. The network-recovery image passed fork, numbered descriptors, pipe poll and EOF, IPC descriptor passing, and process cleanup. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **27 covered files changed since** |
| Multicore kernel | **partial** | Four EL0 processes can overlap. Pi 5 passed the syscall sweeps and all three workers parked and resumed. QEMU checks worker I/O and RP1 completion work has board-specific limits. The boot CPU still coordinates shared kernel state. | [Pi 5 transcript](proofs/pi5-four-cpu-el0-2026-11-28.txt) · [Pi 5 syscall and worker lifecycle](proofs/pi5-p1-syscall-and-smp-2026-12-13.txt) · [Worker I/O regression](scripts/test-worker-io.py) | `f80cea7-dirty` 2026-12-13 (uncommitted build); **22 covered files changed since** |
| Memory and scheduling | **works** (needs re-check) | Physical checks covered demand paging, MMU protections, page magazines, compaction, timer IRQs, and four-core remapping. QEMU covers swap and scheduler stress. | [Pi 5 transcript](proofs/pi5-core-smp-vm-dma-2026-11-27.txt) · [Memory regressions](scripts/test-qemu-memory.py) · [Scheduler regressions](scripts/test-qemu-scheduler.py) | 2026-11-27; build commit not recorded |
| Shell, PTYs, editor and multiplexer | **works** (needs re-check) | Serial shell, pipelines, history, editable files, PTY modes, and detachable umux panes were exercised on the Pi. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Shell workflow capture](proofs/pi5-shell-workflows-2026-11-22.txt) | `b6d669b` 2026-12-05; **24 covered files changed since** |
| USB keyboard shell input | **works** (needs re-check) | The direct-port Pi keyboard typed into the EL0 shell and worked after reconnect. UART displayed output, and the final storage check passed. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **10 covered files changed since** |
| USB hubs, mouse and SuperSpeed | **partial** | QEMU checks storage, keyboard and pointer behind a USB2 hub. General Pi hub and SuperSpeed/UAS use still needs hardware evidence. | [QEMU device regressions](scripts/test-qemu-devices.py) · [Pi 5 transcript](proofs/pi5-usb-accessories-boot-selection-2026-11-24.txt) | 2026-11-24; build commit not recorded |
| ELF runtime and native tools | **partial** | Physical checks covered segmented ELF, PIE, shared libc, POSIX signals, native assembly, C-subset linking and Wasm. Full C self-bootstrap is open. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Native tooling regressions](scripts/test-native-tools.py) | `b6d669b` 2026-12-05; **70 covered files changed since** |
| Local filesystems and package management | **works** (needs re-check) | The tested AArch64 paths cover RAMFS, read-only FAT32 boot, v5 persistence and recovery, app install/rollback, overlays, file watches and locks. /exchange has opt-in writable FAT32. | [Pi 5 transcript](proofs/pi5-storage-migration-power-cut-2026-11-27.txt) · [App lifecycle capture](proofs/pi5-storage-apps-2026-11-24.txt) · [FAT exchange regression](scripts/test-exchange-qemu.py) | 2026-11-27; build commit not recorded |
| OurFS v7 | **partial** | The Pi verified writable USB v7, dirty shared mappings, msync and fsync, and identical data and SHA-256 after reboot. QEMU covers reflinks, snapshots and recovery. Physical SD and NVMe write recovery remain open. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](proofs/pi5-release-acceptance-2026-12-12.txt) · [Writable v7 regressions](scripts/test-ourfs-v7-qemu.py) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **16 covered files changed since** |
| Wired Ethernet and DHCP | **works** (needs re-check) | On the network-recovery image the Pi bound a 120-second DHCP lease, renewed it at T1 while Wi-Fi stayed up, and transferred 16 KiB with TCP half-close at 100 Mbps. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](proofs/pi5-wired-dhcp-renewal-2026-12-13.txt) · [TCP and UDP capture](proofs/pi5-gem-tx-ring-2026-11-27.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **2 covered files changed since** |
| Wired DHCP recovery | **works** (needs re-check) | The Pi passed T1 renewal, T2 rebinding, NAK and lease expiry with carrier still up. Expiry withdrew IPv4 and closed TCP and UDP. A fresh lease restored off-subnet TCP through the DHCP gateway. | [Pi 5 transcript](proofs/pi5-ethernet-recovery-2026-11-27.txt) · [DHCP renewal capture](proofs/pi5-wired-dhcp-renewal-2026-12-13.txt) · [DHCP rebind and NAK capture](proofs/pi5-wired-dhcp-rebind-2026-12-13.txt) · [DHCP expiry and recovery capture](proofs/pi5-wired-dhcp-expiry-2026-12-13.txt) | `f80cea7-dirty` 2026-12-13 (uncommitted build); **3 covered files changed since** |
| Pi 5 Ethernet and Wi-Fi route selection | **partial** | With both uplinks active, the Pi preferred Ethernet. A cable pull moved the default route to Wi-Fi and a 16 KiB TCP echo passed there. Ethernet regained preference after reconnect and manual DHCP activation. Same-destination TCP recovery and the old wired socket error remain QEMU-covered. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Physical route acceptance](docs/p2-wired-acceptance.md#route-selection) · [Physical Wi-Fi TCP capture](proofs/pi5-p2-wifi-tcp-2026-12-13.txt) · [QEMU uplink regression](scripts/test-phase69-qemu.py) · [Two VirtIO NIC recovery fixture](scripts/test-qemu-uplink.py) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **3 covered files changed since** |
| WPA3 Wi-Fi, DNS and ping | **works** (needs re-check) | Physical runs reached WPA3 association, DHCP, DNS and gateway echo. Separate captures show hotspot reconnect and clean disconnect. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) · [DNS and disconnect capture](proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt) · [Reconnect capture](proofs/pi5-hotspot-reconnect-2026-11-22.txt) | `b6d669b` 2026-12-05; **16 covered files changed since** |
| TLS and HTTPS | **partial** | The Pi passed pinned TLS 1.3 encrypted echo over Wi-Fi and served an HTTPS download that Windows validated with the test CA and hostname. QEMU covers RSA-PSS, X25519, AES-256-GCM, persistent trust, ALPN, session resumption and redirects. Broader physical and public-Web coverage remain open. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](proofs/pi5-package-download-2026-11-22.txt) · [Certificate capture](proofs/pi5-pinned-cert-2026-11-22.txt) · [TLS reference-peer tests](scripts/test-tls13-stream.ps1) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **4 covered files changed since** |
| SSH, HTTP, chat and distributed networking | **partial** | Windows fetched files over HTTP and HTTPS from the Pi over Wi-Fi. Stock OpenSSH ran an authenticated command with and without a PTY as the expected UID and GID. QEMU covers rekey, WebSocket, multicast, tunnel and Raft. Wider protocol and deployment coverage remain open. | [Pi 5 network-recovery capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Networking and cluster results](docs/distributed-networking.md) · [Cluster runner](scripts/test-cluster.ps1) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **4 covered files changed since** |
| QEMU desktop and audio | **works** | Emulated hardware exercises the framebuffer desktop, PTY windows, file browsing, image rendering and Intel HDA with a software PCM mixer. | [QEMU display and audio](docs/hdmi-framebuffer.md) · [Device regressions](scripts/test-qemu-devices.py) | None (QEMU or host only) |
| Pi 5 HDMI desktop and audio | **unproven** | The framebuffer path exists. The archived Pi matrix lacks a passing physical desktop and audio session. | [Physical framebuffer status](docs/p2-platform-acceptance.md#hdmi-desktop-at-19201080) · [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **10 covered files changed since** |
| Pi 5 microSD | **partial** | Physical tests read SD sectors and restored controller state. Marked spare v7 SD media passed journal recovery in QEMU. Physical write and recovery are pending. | [Pi 5 transcript](proofs/pi5-microsd-tail-2026-11-24.txt) · [SD register restoration](proofs/pi5-microsd-control0-restore-2026-11-24.txt) · [Spare-media recovery procedure](docs/p2-platform-acceptance.md#sd-and-nvme-interrupted-write-recovery) | 2026-11-24; build commit not recorded |
| Pi 5 external PCIe and NVMe | **probe-only** | The Pi enumerated external PCIe and RP1 windows. Marked spare v7 NVMe media passed journal recovery in QEMU. Physical NVMe attachment, writes and recovery are pending. | [Pi 5 transcript](proofs/pi5-pcie-inventory-pass-2026-11-24.txt) · [NVMe driver status](docs/platform-driver-plan.md) | 2026-11-24; build commit not recorded |
| Pi 5 RP1 GPIO, DMA and MSI-X | **partial** | GPIO pad tests, guarded DMA and deferred IRQ checks ran on hardware. MSI-X reached preflight, and the external GPIO loopback recorded mismatches. | [Pi 5 transcript](proofs/pi5-rp1-dma-edge-2026-11-22.txt) · [MSI-X preflight](proofs/pi5-rp1-msix-2026-11-22.txt) · [GPIO loopback capture](proofs/pi5-rp1-gpio-loop-2026-11-22.txt) | 2026-11-22; build commit not recorded |
| Pi 5 I2C, SPI, PWM and Bluetooth | **probe-only** | Available platform diagnostics enumerate or test selected paths. Attached peripherals and complete Bluetooth operation still require physical acceptance. | [Platform acceptance scope](docs/platform-driver-plan.md) · [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **2 covered files changed since** |
| Pi 5 thermal, RTC and power | **partial** | Physical readings cover temperature, throttle flags and RTC. The indexed RTC capture records invalid firmware alarm responses on that build. | [Pi 5 transcript](proofs/pi5-platform-health-2026-11-22.txt) · [RTC and power capture](proofs/pi5-rtc-power-2026-11-24.txt) | 2026-11-24; build commit not recorded |
| OurHV, isolation and virtual devices | **partial** | QEMU covers nested guests, virtual devices and checkpoint/restore. Core process isolation also passed on Pi. Full guest and device parity remain open. | [OurHV tests and limitations](docs/isolation-runtime.md) · [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **12 covered files changed since** |
| Measured boot and integrity | **partial** | The Pi measured boot, verified ARM crypto, exercised keyring and audit, and reported a cold keyring failure followed by passes. Signed ELF and PAN have separate checks. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Signed execution tests](scripts/test-qemu-security.py) · [Cold-boot PAN transcript](proofs/pi5-slot-b-cold-boot-2026-12-12.txt) | 2026-12-12; build commit not recorded |
| Diagnostics and build verification | **works** (needs re-check) | Physical output covers syscall tracing, core analysis, flight export and packet capture. QEMU and host jobs exercise sanitizers, reproducibility and concurrency models. | [Pi 5 transcript](proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Verification jobs](.github/workflows/verify.yml) | `b6d669b` 2026-12-05; **3 covered files changed since** |
| Pi Zero 2 W boot | **unproven** | The packaged SD image booted the Zero 2 W kernel under QEMU raspi3b, mounted FAT32 and ran EL0 HELLO. Physical Zero 2 W boot is pending. | [Zero 2 W checks](scripts/test-phase70-qemu.py) · [Physical boot procedure](docs/p2-platform-acceptance.md#pi-zero-2-w) | None (QEMU or host only) |
<!-- feature-status:end -->

The kernel is modular and monolithic. Firmware hands control to the AArch64
entry code, the kernel runs at EL1, and applications run with user privileges
at EL0. Secondary CPUs can execute user code and handle selected syscalls
when enabled. The boot CPU still coordinates shared kernel state and most
drivers. [Architecture and decisions](docs/architecture.md#architecture-decisions) · [Boot source](arch/aarch64/boot/firmware.S) · [ELF loader](kernel/process/elf_app.c)

For setup, contributor checks and hardware evidence, see the [maintainer guide](docs/CONTRIBUTING.md). Every document is listed by category in the [documentation index](docs/README.md).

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

The [Pi 5 header-console image ZIP](image_files/OurOS-Pi5-header-AB-network-recovery.zip)
contains a complete USB disk image with two FAT32 boot slots, an exchange
partition, and OurFS v7 `/data`. On December 14, 2026, a Pi 5 cold-booted
slot A from this image and verified USB storage, PAN, and EL0 I/O. Extract
the `.img` and flash it to a USB drive.
[Release manifest](image_files/OurOS-Pi5-header-AB-network-recovery.manifest.json) · [Physical capture](proofs/pi5-network-recovery-2026-12-14.txt)
Flashing replaces the selected drive’s contents. Compatible boot-file
updates preserve `/data`. The standard updater still needs expanded bundle
support for the full current set of apps and symbol files. [Disk image guide](docs/disk-image.md) · [Boot update and rollback](docs/boot-updates.md)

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
The image builder also writes and verifies local ZIPs in `image_files/`.
New `.zip` and `.img` files are ignored by Git (existing history is preserved),
and release archives + SHA-256 checksums are distributed through GitHub Releases
(`scripts/publish-release.py`).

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

The network-recovery image passed writable USB OurFS v7 and shared mapping
checks. A pipeline wrote a file, renamed it, and synchronized it. After
reboot its contents and SHA-256 matched. Separate wired and WPA3 Wi-Fi tests
each transferred 16 KiB to Windows and verified TCP half-close. Windows also
fetched static files over HTTP and HTTPS, and the Pi completed a pinned
TLS 1.3 echo over Wi-Fi. Stock OpenSSH authenticated with a pinned host key
and ran a command as the expected account with and without a PTY.
[December 14 capture](proofs/pi5-network-recovery-2026-12-14.txt) · [Remaining hardware checks](docs/history/next-40-tasks-86-125.md#physical-follow-up-for-the-network-recovery-image)

The December 5, 2026 session exercised the v5 header-console release from
commit `b6d669b` on a physical Pi 5 with a 32 GB SanDisk USB pendrive. The
published disk image is 128 MiB, including a 1 MiB v5 `/data` partition. Local
checks verified the bundled boot files and reproduced the release ZIP
byte for byte. [December 5 Pi capture](proofs/pi5-hardware-acceptance-2026-12-05.txt)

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

The GitHub Actions workflow runs selected Windows, QEMU, reproducibility, and
sanitizer checks and publishes cluster logs, a sample PCAP, traces and benchmark
results. The badge at the top reports hosted CI status. [Workflow](.github/workflows/verify.yml)

Before publishing an update, run the local checks for each affected workflow
job. Treat the update as verified after every required job passes on the exact
commit in GitHub Actions. Keep failed job logs with the matching run when
investigating regressions.

Run the basic boot and platform checks from the repository root after setup.
The platform suite uses Python.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-platform.py
```

## Current limits

OurOS is an experimental system. Every physical result in this README comes
from one Raspberry Pi 5 with one 32 GB SanDisk USB drive and a 3.3 V UART
adapter. No other board has run OurOS, and the RV64, x86-64 and Pi Zero 2 W
targets run only in QEMU. No board is available right now, so rows marked
"needs re-check" keep that mark until the next capture. Hardware results apply
to the board, media, and builds recorded in the captures. The December session used UART and a
USB keyboard. HDMI and microSD were unavailable for that session. The physical
v6 interrupted-write test still needs a dedicated spare drive. The QEMU
desktop, full-duplex HDA audio, VirtIO GPU 2D, OurHV, and virtual PCIe/IOMMU paths have emulator coverage. The Pi
Zero 2 W (`rpi_zero2w`) target boots in QEMU `-M raspi3b` with MMU, heap, BCM2836 local timer IRQs, and Arasan SDHCI FAT32 storage; physical Pi Zero 2 W and Pi 5 CSI/DSI/V3D hardware remain unverified. Software attestation depends on
trust in the running kernel. Update signing protects against network tampering, not against someone at
the UART monitor or with offline access to the boot drive. [Security threat model](docs/security-threat-model.md)
[Detailed status](docs/os-status.md) · [Implementation batches](docs/history/implementation-batches.md) · [Roadmap](docs/remaining-os-roadmap.md) · [Driver plan](docs/platform-driver-plan.md)
[Hardware portability roadmap, tasks 311–370](docs/history/next-60-tasks-311-370.md)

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

## Contributing and security

Tharun Babu created OurOS and maintains it. Anyone may read, use, fork and
change the code under the MIT license, and contributions are welcome. Start
with the [maintainer guide](docs/CONTRIBUTING.md) for the build, the checks and
the commit rules. Report vulnerabilities privately as described in
[SECURITY.md](SECURITY.md).

## License and provenance

Tharun Babu maintains OurOS. The original OurOS source is MIT-licensed.
Raspberry Pi firmware and device-tree assets, radio firmware, and third-party
assets retain their upstream terms. [Maintainer](https://github.com/TharunBabu-05) · [License](LICENSE) · [Provenance and external assets](PROVENANCE.md)
