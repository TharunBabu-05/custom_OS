# Feature status

What OurOS does today, how mature each feature is, and the evidence behind it.
`python scripts/proof-index.py` generates the table from
[feature-status.yml](feature-status.yml) and
[proof-coverage.json](proof-coverage.json). Edit those files, not the table.

<!-- feature-status:begin -->
Maturity describes the scope in each row. A QEMU result covers the emulator setup shown. Hardware check gives the build commit of the newest physical capture and how many files that feature depends on have changed since; a changed count means today's code has not been run on hardware. A C file whose only changes are layout (formatting, with the same C tokens) is not counted. [Status source](../docs/feature-status.yml) · [Pi 5 capture matrix](../proofs/README.md#capture-verification-matrix)

- **works**. The stated scope has a passing physical or emulated result.
- **partial**. Part of the feature works and the row names the remaining gap.
- **probe-only**. Evidence covers discovery, preflight, or diagnostics.
- **unproven**. The requested end-to-end result lacks a passing record.
- **works** (needs re-check). The result held on hardware, but covered files changed since, or the capture's build commit is uncommitted, unrecorded or missing. It is expected to hold until a new capture confirms it.

| Feature | Maturity | Verified scope or current gap | Evidence | Hardware check |
| --- | --- | --- | --- | --- |
| Pi 5 USB boot and UART | **works** (needs re-check) | The header-console profile boots from USB2 BOT into the EL0 shell at 115200 baud. The network-recovery image cold-booted from slot A with the firmware partition, mounted boot slot and kernel hash matching. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](../proofs/pi5-slot-b-cold-boot-2026-12-12.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **6 covered files changed since** |
| Signed A/B updates and watchdog rollback | **works** (needs re-check) | The Pi committed signed slot B, booted it normally, and returned to it after watchdog reset of an uncommitted slot A trial on the preview candidate. The kernel and OurFS sentinel matched after recovery, and the existing account and file survived. | [Pi 5 preview UART excerpts](../proofs/pi5-preview-uart-2026-12-19.txt) · [Pi 5 transcript](../proofs/pi5-release-acceptance-2026-12-12.txt) | `f385bb7` 2026-12-19; **3 covered files changed since** |
| Automatic trial health gate | **works** (needs re-check) | A broken signed trial returned to B. A healthy signed trial committed A, which subsequently booted in ordinary mode. | [Pi 5 transcript](../proofs/pi5-automatic-trial-health-2026-12-12.txt) | 2026-12-12; build commit not recorded |
| RISC-V 64 | **partial** | QEMU boots the RV64 shell and checks dual-hart execution, CoW fork, shared libraries, TCP waits, HTTPS, and v7 storage. Full AArch64 feature parity is open. | [RV64 QEMU results](../docs/riscv64.md) | None (QEMU or host only) |
| x86_64 | **partial** | QEMU checks Multiboot and UEFI, Ring 3 fork/exec, AP scheduling, streaming pipelines, Ethernet, and v7 storage. Full AArch64 feature parity is open. | [x86_64 QEMU results](../docs/x86_64.md) | None (QEMU or host only) |
| EL0 processes and IPC | **works** (needs re-check) | Physical checks covered threads, mutexes, local sockets, signals and namespaces. The network-recovery image passed fork, numbered descriptors, pipe poll and EOF, IPC descriptor passing, and process cleanup. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **39 covered files changed since** |
| Multicore kernel | **partial** | Four EL0 processes can overlap. Pi 5 passed the syscall sweeps and all three workers parked and resumed. QEMU checks worker I/O and RP1 completion work has board-specific limits. The boot CPU still coordinates shared kernel state. | [Pi 5 transcript](../proofs/pi5-four-cpu-el0-2026-11-28.txt) · [Pi 5 syscall and worker lifecycle](../proofs/pi5-p1-syscall-and-smp-2026-12-13.txt) · [Worker I/O regression](../scripts/test-worker-io.py) | `f80cea7-dirty` 2026-12-13 (uncommitted build); **32 covered files changed since** |
| Memory and scheduling | **works** (needs re-check) | Physical checks covered demand paging, MMU protections, page magazines, compaction, timer IRQs, and four-core remapping. QEMU covers swap and scheduler stress. | [Pi 5 transcript](../proofs/pi5-core-smp-vm-dma-2026-11-27.txt) · [Memory regressions](../scripts/test-qemu-memory.py) · [Scheduler regressions](../scripts/test-qemu-scheduler.py) | 2026-11-27; build commit not recorded |
| Shell, PTYs, editor and multiplexer | **works** (needs re-check) | Serial shell, pipelines, history, editable files, PTY modes, and detachable umux panes were exercised on the Pi. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Shell workflow capture](../proofs/pi5-shell-workflows-2026-11-22.txt) | `b6d669b` 2026-12-05; **34 covered files changed since** |
| USB keyboard shell input | **works** (needs re-check) | The direct-port Pi keyboard typed into the EL0 shell and worked after reconnect. UART displayed output, and the final storage check passed. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **10 covered files changed since** |
| USB hubs, mouse and SuperSpeed | **partial** | QEMU checks storage, keyboard and pointer behind a USB2 hub. General Pi hub and SuperSpeed/UAS use still needs hardware evidence. | [QEMU device regressions](../scripts/test-qemu-devices.py) · [Pi 5 transcript](../proofs/pi5-usb-accessories-boot-selection-2026-11-24.txt) | 2026-11-24; build commit not recorded |
| ELF runtime and native tools | **partial** | Physical checks covered segmented ELF, PIE, shared libc, POSIX signals, native assembly, C-subset linking and Wasm. Full C self-bootstrap is open. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Native tooling regressions](../scripts/test-native-tools.py) | `b6d669b` 2026-12-05; **105 covered files changed since** |
| Local filesystems and package management | **works** (needs re-check) | The tested AArch64 paths cover RAMFS, read-only FAT32 boot, v5 persistence and recovery, app install/rollback, overlays, file watches and locks. /exchange has opt-in writable FAT32. | [Pi 5 transcript](../proofs/pi5-storage-migration-power-cut-2026-11-27.txt) · [App lifecycle capture](../proofs/pi5-storage-apps-2026-11-24.txt) · [FAT exchange regression](../scripts/test-exchange-qemu.py) | 2026-11-27; build commit not recorded |
| OurFS v7 | **partial** | The Pi verified writable USB v7, dirty shared mappings, msync and fsync, and identical data and SHA-256 after reboot. QEMU covers reflinks, snapshots and recovery. Physical SD and NVMe write recovery remain open. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](../proofs/pi5-release-acceptance-2026-12-12.txt) · [Writable v7 regressions](../scripts/test-ourfs-v7-qemu.py) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **19 covered files changed since** |
| Wired Ethernet and DHCP | **works** (needs re-check) | On the network-recovery image the Pi bound a 120-second DHCP lease, renewed it at T1 while Wi-Fi stayed up, and transferred 16 KiB with TCP half-close at 100 Mbps. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](../proofs/pi5-wired-dhcp-renewal-2026-12-13.txt) · [TCP and UDP capture](../proofs/pi5-gem-tx-ring-2026-11-27.txt) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **2 covered files changed since** |
| Wired DHCP recovery | **works** (needs re-check) | The Pi passed T1 renewal, T2 rebinding, NAK and lease expiry with carrier still up. Expiry withdrew IPv4 and closed TCP and UDP. A fresh lease restored off-subnet TCP through the DHCP gateway. | [Pi 5 transcript](../proofs/pi5-ethernet-recovery-2026-11-27.txt) · [DHCP renewal capture](../proofs/pi5-wired-dhcp-renewal-2026-12-13.txt) · [DHCP rebind and NAK capture](../proofs/pi5-wired-dhcp-rebind-2026-12-13.txt) · [DHCP expiry and recovery capture](../proofs/pi5-wired-dhcp-expiry-2026-12-13.txt) | `f80cea7-dirty` 2026-12-13 (uncommitted build); **3 covered files changed since** |
| Pi 5 Ethernet and Wi-Fi route selection | **partial** | With both uplinks active, the Pi preferred Ethernet. A cable pull moved the default route to Wi-Fi and a 16 KiB TCP echo passed there. Ethernet regained preference after reconnect and manual DHCP activation. Same-destination TCP recovery and the old wired socket error remain QEMU-covered. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Physical route acceptance](../docs/p2-wired-acceptance.md#route-selection) · [Physical Wi-Fi TCP capture](../proofs/pi5-p2-wifi-tcp-2026-12-13.txt) · [QEMU uplink regression](../scripts/test-phase69-qemu.py) · [Two VirtIO NIC recovery fixture](../scripts/test-qemu-uplink.py) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **3 covered files changed since** |
| WPA3 Wi-Fi, DNS and ping | **works** (needs re-check) | Physical runs reached WPA3 association, DHCP, DNS and gateway echo. Separate captures show hotspot reconnect and clean disconnect. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) · [DNS and disconnect capture](../proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt) · [Reconnect capture](../proofs/pi5-hotspot-reconnect-2026-11-22.txt) | `b6d669b` 2026-12-05; **17 covered files changed since** |
| TLS and HTTPS | **partial** | The Pi passed pinned TLS 1.3 encrypted echo over Wi-Fi and served an HTTPS download that Windows validated with the test CA and hostname. QEMU covers RSA-PSS, X25519, AES-256-GCM, persistent trust, ALPN, session resumption and redirects, plus RFC 5280 path validation with P-384, Ed25519 and RSA-PSS chains, CRL revocation, name constraints and client certificates. Broader physical and public-Web coverage remain open. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Pi 5 transcript](../proofs/pi5-package-download-2026-11-22.txt) · [Certificate capture](../proofs/pi5-pinned-cert-2026-11-22.txt) · [TLS reference-peer tests](../scripts/test-tls13-stream.ps1) · [PKIX QEMU acceptance](../scripts/test-pkix-qemu.py) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **5 covered files changed since** |
| SSH, HTTP, chat and distributed networking | **partial** | Windows fetched files over HTTP and HTTPS from the Pi over Wi-Fi. Stock OpenSSH ran an authenticated command with and without a PTY as the expected UID and GID. QEMU covers rekey, WebSocket, multicast, tunnel and Raft. Wider protocol and deployment coverage remain open. | [Pi 5 network-recovery capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Networking and cluster results](../docs/distributed-networking.md) · [Cluster runner](../scripts/test-cluster.ps1) | `dbbbc4c-dirty` 2026-12-14 (uncommitted build); **4 covered files changed since** |
| QEMU desktop and audio | **works** | Emulated hardware exercises the framebuffer desktop, PTY windows, file browsing, image rendering and Intel HDA with a software PCM mixer. | [QEMU display and audio](../docs/hdmi-framebuffer.md) · [Device regressions](../scripts/test-qemu-devices.py) | None (QEMU or host only) |
| Pi 5 HDMI desktop and audio | **unproven** | The framebuffer path exists. The archived Pi matrix lacks a passing physical desktop and audio session. | [Physical framebuffer status](../docs/p2-platform-acceptance.md#hdmi-desktop-at-19201080) · [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **11 covered files changed since** |
| Pi 5 microSD | **partial** | Physical tests read SD sectors and restored controller state. Marked spare v7 SD media passed journal recovery in QEMU. Physical write and recovery are pending. | [Pi 5 transcript](../proofs/pi5-microsd-tail-2026-11-24.txt) · [SD register restoration](../proofs/pi5-microsd-control0-restore-2026-11-24.txt) · [Spare-media recovery procedure](../docs/p2-platform-acceptance.md#sd-and-nvme-interrupted-write-recovery) | 2026-11-24; build commit not recorded |
| Pi 5 external PCIe and NVMe | **probe-only** | The Pi enumerated external PCIe and RP1 windows. Marked spare v7 NVMe media passed journal recovery in QEMU. Physical NVMe attachment, writes and recovery are pending. | [Pi 5 transcript](../proofs/pi5-pcie-inventory-pass-2026-11-24.txt) · [NVMe driver status](../docs/platform-driver-plan.md) | 2026-11-24; build commit not recorded |
| Pi 5 RP1 GPIO, DMA and MSI-X | **partial** | GPIO pad tests, guarded DMA and deferred IRQ checks ran on hardware. MSI-X reached preflight, and the external GPIO loopback recorded mismatches. | [Pi 5 transcript](../proofs/pi5-rp1-dma-edge-2026-11-22.txt) · [MSI-X preflight](../proofs/pi5-rp1-msix-2026-11-22.txt) · [GPIO loopback capture](../proofs/pi5-rp1-gpio-loop-2026-11-22.txt) | 2026-11-22; build commit not recorded |
| Pi 5 I2C, SPI, PWM and Bluetooth | **probe-only** | Available platform diagnostics enumerate or test selected paths. Attached peripherals and complete Bluetooth operation still require physical acceptance. | [Platform acceptance scope](../docs/platform-driver-plan.md) · [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **2 covered files changed since** |
| Pi 5 thermal, RTC and power | **partial** | Physical readings cover temperature, throttle flags and RTC. The indexed RTC capture records invalid firmware alarm responses on that build. | [Pi 5 transcript](../proofs/pi5-platform-health-2026-11-22.txt) · [RTC and power capture](../proofs/pi5-rtc-power-2026-11-24.txt) | 2026-11-24; build commit not recorded |
| OurHV, isolation and virtual devices | **partial** | QEMU covers nested guests, virtual devices and checkpoint/restore. Core process isolation also passed on Pi. Full guest and device parity remain open. | [OurHV tests and limitations](../docs/isolation-runtime.md) · [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) | `b6d669b` 2026-12-05; **16 covered files changed since** |
| Measured boot and integrity | **partial** | The Pi measured boot, verified ARM crypto, exercised keyring and audit, and reported a cold keyring failure followed by passes. Signed ELF and PAN have separate checks. Remote attestation over HTTPS is tested on QEMU only. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Signed execution tests](../scripts/test-qemu-security.py) · [Cold-boot PAN transcript](../proofs/pi5-slot-b-cold-boot-2026-12-12.txt) · [Remote attestation test](../scripts/test-attest-qemu.py) | 2026-12-12; build commit not recorded |
| Diagnostics and build verification | **works** (needs re-check) | Physical output covers syscall tracing, core analysis, flight export and packet capture. QEMU and host jobs exercise sanitizers, reproducibility and concurrency models. | [Pi 5 transcript](../proofs/pi5-hardware-acceptance-2026-12-05.txt) · [Verification jobs](../.github/workflows/verify.yml) | `b6d669b` 2026-12-05; **3 covered files changed since** |
| Pi Zero 2 W boot | **unproven** | The packaged SD image booted the Zero 2 W kernel under QEMU raspi3b, mounted FAT32 and ran EL0 HELLO. Physical Zero 2 W boot is pending. | [Zero 2 W checks](../scripts/test-phase70-qemu.py) · [Physical boot procedure](../docs/p2-platform-acceptance.md#pi-zero-2-w) | None (QEMU or host only) |
<!-- feature-status:end -->

## Raspberry Pi 5 hardware sessions

All physical results come from one Raspberry Pi 5 with a 32 GB SanDisk USB
pendrive and a 3.3 V UART adapter.

The network-recovery image passed writable USB OurFS v7 and shared mapping
checks. A pipeline wrote a file, renamed it, and synchronized it. After
reboot its contents and SHA-256 matched. Separate wired and WPA3 Wi-Fi tests
each transferred 16 KiB to Windows and verified TCP half-close. Windows also
fetched static files over HTTP and HTTPS, and the Pi completed a pinned
TLS 1.3 echo over Wi-Fi. Stock OpenSSH authenticated with a pinned host key
and ran a command as the expected account with and without a PTY.
[December 14 capture](../proofs/pi5-network-recovery-2026-12-14.txt) · [Remaining hardware checks](history/next-40-tasks-86-125.md#physical-follow-up-for-the-network-recovery-image)

The December 5, 2026 session exercised the v5 header-console release from
commit `b6d669b`. The published disk image is 128 MiB, including a 1 MiB v5
`/data` partition. Local checks verified the bundled boot files and
reproduced the release ZIP byte for byte.
[December 5 Pi capture](../proofs/pi5-hardware-acceptance-2026-12-05.txt)

On December 12, 2026, the Pi committed a signed B trial of the
full-distribution image and returned to B after a watchdog reset in an
uncommitted A trial. The v7 integrity check and sentinel passed at every
checkpoint, and a later cold boot kept slot B and passed USB read, PAN,
process isolation and fork checks. The automatic trial health check passed
both ways: a trial with an invalid `HELLO.ELF` returned to slot B, and a
healthy trial committed slot A and booted it again with `tryboot=0`.
[A/B transcript](../proofs/pi5-release-acceptance-2026-12-12.txt) · [Slot B cold boot](../proofs/pi5-slot-b-cold-boot-2026-12-12.txt) · [Trial health](../proofs/pi5-automatic-trial-health-2026-12-12.txt)

Earlier physical captures cover [v4-to-v5 import and interrupted-write recovery](../proofs/pi5-storage-migration-power-cut-2026-11-27.txt),
[application install, upgrade, rollback, and uninstall](../proofs/pi5-storage-apps-2026-11-24.txt),
[wired DHCP](../proofs/pi5-wired-dhcp-bound-2026-11-27.txt),
[Wi-Fi DNS and disconnect](../proofs/pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt),
[hotspot reconnect](../proofs/pi5-hotspot-reconnect-2026-11-22.txt),
[HTTPS package download](../proofs/pi5-package-download-2026-11-22.txt),
and [read-only microSD access](../proofs/pi5-microsd-tail-2026-11-24.txt).
The [capture index](../proofs/README.md) lists every session.

## QEMU and host tests

The GitHub Actions workflow runs Windows, QEMU, reproducibility and sanitizer
checks and publishes cluster logs, a sample PCAP, traces and benchmark
results. Treat a change as verified after every required job passes on the
exact commit. [Workflow](../.github/workflows/verify.yml) · [Local replay](../scripts/replay-ci.py)

The cross-architecture acceptance suite checks the shell, exec, fork,
pipelines and persistence on AArch64, RV64 and x86-64. The x86-64 suite also
verifies seven-stage streaming and pipeline file redirection.
[x86-64 build and verification](x86_64.md) · [RV64 status](riscv64.md)
