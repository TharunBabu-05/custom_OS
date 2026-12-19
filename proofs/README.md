# Raspberry Pi 5 hardware evidence

Run `powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify-proof.ps1 -All` from the repository root to check the archive. Add `-Update` to regenerate this matrix and the root README feature table. Use `-Capture` with a transcript path for strict replay of a fresh run.

Each capture is listed in [captures.json](captures.json) with its date, board, known build commit, scope, counts, anomalies and normalized SHA-256 hash. For a new capture, archive the text and review its context before adding a record. If the record's commit is unknown, the index reads the `Build commit=` line that the kernel prints after its boot banner; a metadata commit must agree with any such line. Historical failures and intentional negative tests remain in the archive.

<!-- verify-proof:begin -->
## Capture verification matrix

**199 captures classified.** PASS counts printed assertions. FAIL counts explicit FAIL and fatal or panic lines. Other diagnostics and known limitations appear in the last column. A zero count only means the transcript has no matching lines. Commit is the metadata value or the `Build commit=` line printed by the kernel; `Multiple` means the capture spans more than one build and the hashes appear in the last column; `Unrecorded` means neither source has it. [Capture metadata and SHA-256 hashes](captures.json)

| Capture | Date | Board | Commit | Scope | PASS | FAIL | Known anomalies and diagnostics |
| --- | --- | --- | --- | --- | ---: | ---: | --- |
| [pi5-preview-uart-2026-12-19.txt](pi5-preview-uart-2026-12-19.txt) | 2026-12-19 | Pi 5 (header UART) | `f385bb78c4a8` | Physical USB A/B trial commit, ordinary reboot, watchdog rollback and account/file continuity, plus UART operations checks | 7 | 0 | Selected operator-supplied excerpts. The available trial A excerpt omits its kernel and sentinel hashes before the watchdog reset. Windows readback differed in FAT32 system metadata. Exact whole-image flash identity and formal five-boot capture remain pending. |
| [pi5-network-recovery-2026-12-14.txt](pi5-network-recovery-2026-12-14.txt) | 2026-12-14 | Pi 5 (header UART) | `dbbbc4c5a37b-dirty` | USB slot A and PAN, EL0 I/O and shared mappings, writable v7 reboot readback, Ethernet and WPA3 Wi-Fi TCP half-close, concurrent route preference, T1 renewal and cable-pull recovery, HTTP and HTTPS GET, pinned TLS 1.3 echo, and stock OpenSSH command and PTY | 25 | 0 | Selected operator-supplied excerpts. The mounted kernel hash and release fingerprint tie this run to the sources in fa8596f. The TCP exchanges were captured separately. The concurrent uplink follow-up shows Ethernet preference and a completed T1 renewal while Wi-Fi remained online. Physical recovery restored Ethernet preference after restarting the DHCP fixture and manually requesting a lease. The TCP echo during the outage used the Wi-Fi peer. Initial HTTP lacked a writable mount and initial TLS lacked UTC. The retries passed. `Unknown command.` x1, `shell: unknown command` x1 |
| [pi5-p1-syscall-and-smp-2026-12-13.txt](pi5-p1-syscall-and-smp-2026-12-13.txt) | 2026-12-13 | Pi 5 (header UART) | `f80cea73e22a-dirty` | P1 syscall sweeps, filter inheritance, worker park and resume, SGIs and resource cleanup | 15 | 0 | Syscall fixtures ran on all four lanes. The overlap counter recorded zero concurrent pairs in this run. |
| [pi5-p2-wifi-tcp-2026-12-13.txt](pi5-p2-wifi-tcp-2026-12-13.txt) | 2026-12-13 | Pi 5 (header UART) | `e23c6a1763d1-dirty` | P2 physical Wi-Fi IPv4 route, 16 KiB TCP echo and half-close | 3 | 0 | Wired DHCP timed out with no replies. This transcript covers an on-link Wi-Fi peer. |
| [pi5-wired-dhcp-expiry-2026-12-13.txt](pi5-wired-dhcp-expiry-2026-12-13.txt) | 2026-12-13 | Pi 5 (header UART) | `f80cea73e22a-dirty` | Wired DHCP lease expiry, address and socket cleanup, and off-subnet TCP recovery after a fresh lease | 6 | 0 | Boot identification comes from the preceding Pi acceptance transcript. The expiry and recovery evidence is from user-supplied UART excerpts and paired Windows logs. Before expiry, the second TCP connection was refused after the one-shot Windows echo server exited. The full raw run also contains expiry and recovery and is archived in pi5-wired-dhcp-rebind-2026-12-13.txt. |
| [pi5-wired-dhcp-rebind-2026-12-13.txt](pi5-wired-dhcp-rebind-2026-12-13.txt) | 2026-12-13 | Pi 5 (header UART) | `f80cea73e22a-dirty` | Wired DHCP rebinding, authoritative NAK, expiry, off-subnet TCP cleanup and recovery | 7 | 0 | Full UART capture with echoed edits normalized. One mistyped ehtprobe command is retained. The second TCP connection before expiry was refused after the one-shot Windows echo server exited. `shell: unknown command` x1, `Unknown command.` x1 |
| [pi5-wired-dhcp-renewal-2026-12-13.txt](pi5-wired-dhcp-renewal-2026-12-13.txt) | 2026-12-13 | Pi 5 (header UART) | `f80cea73e22a-dirty` | Wired DHCP bound and first unicast T1 renewal completed on Pi | 1 | 0 | Full UART capture with echoed edits normalized. |
| [pi5-automatic-trial-health-2026-12-12.txt](pi5-automatic-trial-health-2026-12-12.txt) | 2026-12-12 | Pi 5 (header UART) | Unrecorded | Automatic health gate on a rejected trial and an accepted trial | 9 | 0 | The signed broken application was an intentional negative test. Four NUL reset bytes and trailing whitespace were removed. |
| [pi5-release-acceptance-2026-12-12.txt](pi5-release-acceptance-2026-12-12.txt) | 2026-12-12 | Pi 5 (header UART) | Unrecorded | Signed A/B commit, ordinary reboot and physical watchdog fallback | 9 | 0 | The capture starts at the slot A shell. Four NUL bytes at reset boundaries were removed. |
| [pi5-slot-b-cold-boot-2026-12-12.txt](pi5-slot-b-cold-boot-2026-12-12.txt) | 2026-12-12 | Pi 5 (header UART) | Unrecorded | Cold boot into slot B with v7 integrity, PAN and EL0 checks | 8 | 0 | Three NUL reset bytes were removed from the transcript. |
| [pi5-hardware-acceptance-2026-12-05.txt](pi5-hardware-acceptance-2026-12-05.txt) | 2026-12-05 | Pi 5 (header UART) | `b6d669b` | Physical platform, core OS, security, shell, storage and networking matrix | 37 | 0 | The capture records a first-run keyring failure and later USB keyboard waiting status alongside successful checks. |
| [pi5-firmware-dtb-high-2026-11-29.txt](pi5-firmware-dtb-high-2026-11-29.txt) | 2026-11-29 | Pi 5 (header UART) | Unrecorded | Firmware boot with DTB relocated to 32 MiB | 0 | 0 | None recorded |
| [pi5-tcp-server-2026-11-29.txt](pi5-tcp-server-2026-11-29.txt) | 2026-11-29 | Pi 5 (UART profile unrecorded) | Unrecorded | TCP server | 6 | 0 | None recorded |
| [pi5-timer-deadlines-and-sd-2026-11-29.txt](pi5-timer-deadlines-and-sd-2026-11-29.txt) | 2026-11-29 | Pi 5 (UART profile unrecorded) | Unrecorded | Timer deadlines and SD | 6 | 0 | None recorded |
| [pi5-asids-2026-11-28.txt](pi5-asids-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | ASIDs | 9 | 0 | None recorded |
| [pi5-cached-text-usb-2026-11-28.txt](pi5-cached-text-usb-2026-11-28.txt) | 2026-11-28 | Pi 5 (header UART) | Unrecorded | Cached text USB | 3 | 0 | None recorded |
| [pi5-cached-user-2026-11-28.txt](pi5-cached-user-2026-11-28.txt) | 2026-11-28 | Pi 5 (header UART) | Unrecorded | Cached user | 11 | 0 | `App load failed:` x5 |
| [pi5-four-cpu-el0-2026-11-28.txt](pi5-four-cpu-el0-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Four simultaneous EL0 processes, secondary timer preemption and cleanup | 0 | 0 | None recorded |
| [pi5-idle-deadlines-2026-11-28.txt](pi5-idle-deadlines-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Idle deadlines | 4 | 0 | `App load failed:` x2 |
| [pi5-memory-benchmark-dtb-2026-11-28.txt](pi5-memory-benchmark-dtb-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Memory benchmark DTB | 3 | 0 | None recorded |
| [pi5-scalar-syscalls-partial-2026-11-28.txt](pi5-scalar-syscalls-partial-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Scalar syscalls partial | 4 | 0 | Worker syscall coverage reached mask 0xf. The exec and policy checks hit their time limit. |
| [pi5-segmented-elf-2026-11-28.txt](pi5-segmented-elf-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Segmented ELF | 3 | 0 | None recorded |
| [pi5-shared-pmm-2026-11-28.txt](pi5-shared-pmm-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Shared PMM | 3 | 0 | None recorded |
| [pi5-worker-timers-2026-11-28.txt](pi5-worker-timers-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Worker timers | 3 | 0 | None recorded |
| [pi5-writeback-heap-2026-11-28.txt](pi5-writeback-heap-2026-11-28.txt) | 2026-11-28 | Pi 5 (UART profile unrecorded) | Unrecorded | Writeback heap | 5 | 0 | None recorded |
| [pi5-core-smp-vm-dma-2026-11-27.txt](pi5-core-smp-vm-dma-2026-11-27.txt) | 2026-11-27 | Pi 5 (header UART) | Unrecorded | Concurrent EL0, demand paging, TLB remap and cached RP1 DMA | 10 | 0 | None recorded |
| [pi5-ethernet-recovery-2026-11-27.txt](pi5-ethernet-recovery-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet recovery | 3 | 0 | TCP and carrier recovery passed. The UDP echo timed out. `child exit=1` x1 |
| [pi5-gem-tx-ring-2026-11-27.txt](pi5-gem-tx-ring-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | GEM TX ring | 6 | 0 | None recorded |
| [pi5-storage-migration-power-cut-2026-11-27.txt](pi5-storage-migration-power-cut-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | v4-to-v5 import and v5 interrupted-write recovery | 1 | 0 | None recorded |
| [pi5-udp-probes-2026-11-27.txt](pi5-udp-probes-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | UDP probes | 2 | 0 | Three distinct probes matched. The Pi also recorded two mismatched replies and five full-queue drops. |
| [pi5-wired-cleanup-2026-11-27.txt](pi5-wired-cleanup-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Wired cleanup | 2 | 0 | DHCP produced no OFFER or ACK. The Windows ping targeted the laptop address. |
| [pi5-wired-dhcp-bound-2026-11-27.txt](pi5-wired-dhcp-bound-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Wired DHCP bound | 0 | 0 | Windows recorded three T1 ACKs. The Pi excerpt ends before its renewal counter advances. |
| [pi5-wired-dhcp-probe-2026-11-27.txt](pi5-wired-dhcp-probe-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Wired DHCP probe | 1 | 0 | The capture verifies cancellation and cleanup. OFFER and ACK remained unobserved. |
| [pi5-wired-dhcp-timeout-2026-11-27.txt](pi5-wired-dhcp-timeout-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Wired DHCP timeout | 1 | 1 | Three Discover requests received no frames. Application resource restoration failed. `FAIL:` x1 |
| [pi5-wired-renewal-timeout-2026-11-27.txt](pi5-wired-renewal-timeout-2026-11-27.txt) | 2026-11-27 | Pi 5 (UART profile unrecorded) | Unrecorded | Wired renewal timeout | 2 | 0 | No lease bound. Renewal was refused and the Windows ping did not prove the Pi address. |
| [pi5-ethernet-recovery-initial-2026-11-26.txt](pi5-ethernet-recovery-initial-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet recovery initial | 3 | 0 | UDP passed. TCP reached the process deadline before completing. `child exit=124` x1 |
| [pi5-event-wait-2026-11-26.txt](pi5-event-wait-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Event wait | 4 | 0 | None recorded |
| [pi5-file-mappings-2026-11-26.txt](pi5-file-mappings-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Read-only and private EL0 file mappings and descriptor lifetime | 4 | 0 | None recorded |
| [pi5-interprocessor-irqs-2026-11-26.txt](pi5-interprocessor-irqs-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Interprocessor IRQs | 8 | 0 | None recorded |
| [pi5-named-ipc-2026-11-26.txt](pi5-named-ipc-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Named IPC | 3 | 0 | `App load failed:` x1, `Unknown command.` x1 |
| [pi5-netstat-idle-2026-11-26.txt](pi5-netstat-idle-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Netstat idle | 2 | 0 | None recorded |
| [pi5-page-placement-2026-11-26.txt](pi5-page-placement-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Page placement | 2 | 0 | None recorded |
| [pi5-process-events-2026-11-26.txt](pi5-process-events-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Process events | 3 | 0 | `child exit=125` x1 |
| [pi5-process-permissions-2026-11-26.txt](pi5-process-permissions-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Process permissions | 7 | 0 | None recorded |
| [pi5-secondary-cores-2026-11-26.txt](pi5-secondary-cores-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Secondary cores | 6 | 0 | `shell: unknown command` x1 |
| [pi5-services-2026-11-26.txt](pi5-services-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Services | 2 | 0 | None recorded |
| [pi5-smp-page-leases-2026-11-26.txt](pi5-smp-page-leases-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Smp page leases | 5 | 0 | The UART discarded a line with a receive error. `Serial receive error` x1 |
| [pi5-smp-page-remap-2026-11-26.txt](pi5-smp-page-remap-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Smp page remap | 2 | 0 | `Unknown command.` x1 |
| [pi5-smp-work-queue-2026-11-26.txt](pi5-smp-work-queue-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Smp work queue | 12 | 0 | The UART discarded a line with a receive error. `Serial receive error` x1 |
| [pi5-socket-readiness-udp-2026-11-26.txt](pi5-socket-readiness-udp-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | Socket readiness UDP | 2 | 0 | None recorded |
| [pi5-system-stats-2026-11-26.txt](pi5-system-stats-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | System stats | 3 | 0 | None recorded |
| [pi5-tcp-deadlines-2026-11-26.txt](pi5-tcp-deadlines-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | TCP deadlines | 1 | 0 | None recorded |
| [pi5-tcp-half-close-2026-11-26.txt](pi5-tcp-half-close-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | TCP half close | 2 | 0 | None recorded |
| [pi5-user-timers-2026-11-26.txt](pi5-user-timers-2026-11-26.txt) | 2026-11-26 | Pi 5 (UART profile unrecorded) | Unrecorded | User timers | 2 | 0 | `App load failed:` x1, `child exit=125` x1 |
| [pi5-worker-recovery-2026-11-26.txt](pi5-worker-recovery-2026-11-26.txt) | 2026-11-26 | Pi 5 (header UART) | Unrecorded | Worker recovery | 9 | 0 | Repeated shell command rejections followed the worker and reboot checks. `shell: unknown command` x22 |
| [pi5-process-capacity-2026-11-25.txt](pi5-process-capacity-2026-11-25.txt) | 2026-11-25 | Pi 5 (header UART) | Unrecorded | Process capacity | 2 | 0 | None recorded |
| [pi5-process-trees-2026-11-25.txt](pi5-process-trees-2026-11-25.txt) | 2026-11-25 | Pi 5 (header UART) | Unrecorded | Process trees | 2 | 0 | `child exit=2` x1 |
| [pi5-scheduling-2026-11-25.txt](pi5-scheduling-2026-11-25.txt) | 2026-11-25 | Pi 5 (header UART) | Unrecorded | Scheduling | 3 | 0 | None recorded |
| [pi5-archives-pass-2026-11-24.txt](pi5-archives-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Archives pass | 2 | 0 | Some shell invocations were rejected before the archive checks ran. `shell: unknown command` x2 |
| [pi5-core-os-2026-11-24.txt](pi5-core-os-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | Core os | 4 | 0 | The missing ELF and unsupported shell command are visible in the transcript. `shell: unknown command` x1, `App load failed:` x1 |
| [pi5-cpu-atomic-abort-2026-11-24.txt](pi5-cpu-atomic-abort-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | CPU inventory and uncached exclusive-load fault investigation | 0 | 1 | The uncached exclusive-load probe halted the CPU. `FATAL` x1, `CPU halted` x1 |
| [pi5-descriptors-pass-2026-11-24.txt](pi5-descriptors-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Descriptors pass | 3 | 0 | A deliberately missing ELF exercised the failure path. `App load failed:` x1, `Unknown command.` x1 |
| [pi5-ethernet-address-pass-2026-11-24.txt](pi5-ethernet-address-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet address pass | 1 | 0 | None recorded |
| [pi5-ethernet-arp-pass-2026-11-24.txt](pi5-ethernet-arp-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet ARP pass | 2 | 0 | None recorded |
| [pi5-ethernet-arp-setup-2026-11-24.txt](pi5-ethernet-arp-setup-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet ARP setup | 1 | 0 | The link negotiated. ARP stopped during MAC setup. |
| [pi5-ethernet-ipv4-pass-2026-11-24.txt](pi5-ethernet-ipv4-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet ipv4 pass | 3 | 0 | None recorded |
| [pi5-ethernet-link-2026-11-24.txt](pi5-ethernet-link-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet link | 1 | 0 | None recorded |
| [pi5-ethernet-link-pending-2026-11-24.txt](pi5-ethernet-link-pending-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet link pending | 1 | 0 | Negotiation stayed pending and the ARP DMA test did not start. |
| [pi5-ethernet-loopback-2026-11-24.txt](pi5-ethernet-loopback-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet loopback | 4 | 0 | None recorded |
| [pi5-ethernet-mdio-no-reply-2026-11-24.txt](pi5-ethernet-mdio-no-reply-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet MDIO no reply | 1 | 0 | GEM responded while the PHY did not answer three MDIO probes. |
| [pi5-ethernet-phy-reset-2026-11-24.txt](pi5-ethernet-phy-reset-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet PHY reset | 1 | 0 | PHY ID was readable while reset was held released. A later probe lost the reply after restoration. |
| [pi5-ethernet-tcp-pass-2026-11-24.txt](pi5-ethernet-tcp-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet TCP pass | 1 | 0 | `child exit=1` x2 |
| [pi5-ethernet-udp-pass-2026-11-24.txt](pi5-ethernet-udp-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Ethernet UDP pass | 2 | 0 | The initial echo tried port 4. The listener was on port 4040. `child exit=1` x1 |
| [pi5-file-handles-pass-2026-11-24.txt](pi5-file-handles-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | File handles pass | 3 | 0 | None recorded |
| [pi5-media-pass-2026-11-24.txt](pi5-media-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Media pass | 4 | 0 | None recorded |
| [pi5-microsd-card-detect-2026-11-24.txt](pi5-microsd-card-detect-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | MicroSD card detect | 1 | 0 | None recorded |
| [pi5-microsd-cmd17-restore-2026-11-24.txt](pi5-microsd-cmd17-restore-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | MicroSD CMD17 restore | 1 | 0 | None recorded |
| [pi5-microsd-control0-restore-2026-11-24.txt](pi5-microsd-control0-restore-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | MicroSD control0 restore | 1 | 0 | None recorded |
| [pi5-microsd-tail-2026-11-24.txt](pi5-microsd-tail-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | MicroSD tail | 5 | 0 | None recorded |
| [pi5-pcie-inventory-pass-2026-11-24.txt](pi5-pcie-inventory-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | PCIe inventory pass | 1 | 0 | None recorded |
| [pi5-pipe-chain-2026-11-24.txt](pi5-pipe-chain-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | Pipe chain | 2 | 0 | None recorded |
| [pi5-rtc-power-2026-11-24.txt](pi5-rtc-power-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | RTC power | 1 | 0 | RTC read, set, and remount passed. The alarm queries received an invalid firmware response. |
| [pi5-serial-batch-pass-2026-11-24.txt](pi5-serial-batch-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Serial batch pass | 2 | 0 | None recorded |
| [pi5-storage-apps-2026-11-24.txt](pi5-storage-apps-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | Storage apps | 3 | 0 | None recorded |
| [pi5-text-pipelines-pass-2026-11-24.txt](pi5-text-pipelines-pass-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | Text pipelines pass | 2 | 0 | `Unknown command.` x1 |
| [pi5-usb-accessories-boot-selection-2026-11-24.txt](pi5-usb-accessories-boot-selection-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | USB accessories boot selection | 0 | 0 | An accessory was selected as storage and /boot remained unmounted. |
| [pi5-usb-keyboard-live-sd-host-2026-11-24.txt](pi5-usb-keyboard-live-sd-host-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | USB keyboard live SD host | 5 | 0 | `Unknown command.` x1 |
| [pi5-usb-keyboard-port-2026-11-24.txt](pi5-usb-keyboard-port-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | USB keyboard port | 1 | 0 | A port change was recorded with no attached device at the time of the status sample. |
| [pi5-v5-file-recovery-2026-11-24.txt](pi5-v5-file-recovery-2026-11-24.txt) | 2026-11-24 | Pi 5 (header UART) | Unrecorded | V5 file recovery | 2 | 0 | None recorded |
| [pi5-wav-serial-retest-2026-11-24.txt](pi5-wav-serial-retest-2026-11-24.txt) | 2026-11-24 | Pi 5 (UART profile unrecorded) | Unrecorded | WAV serial retest | 1 | 0 | Several early commands returned exit 2 before the input retest. `child exit=2` x8 |
| [pi5-app-lifecycle-boot-2026-11-22.txt](pi5-app-lifecycle-boot-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | Phase 6 boot and empty managed-app listing | 0 | 0 | None recorded |
| [pi5-binary-tools-2026-11-22.txt](pi5-binary-tools-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Binary tools | 0 | 0 | `child exit=1` x1 |
| [pi5-data-v5-boot-2026-11-22.txt](pi5-data-v5-boot-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | Data v5 boot | 0 | 0 | None recorded |
| [pi5-device-inventory-2026-11-22.txt](pi5-device-inventory-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Device inventory | 0 | 0 | None recorded |
| [pi5-dhcp-renewal-2026-11-22.txt](pi5-dhcp-renewal-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | DHCP renewal | 1 | 0 | None recorded |
| [pi5-directory-tools-2026-11-22.txt](pi5-directory-tools-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Directory tools | 0 | 0 | None recorded |
| [pi5-hotspot-reconnect-2026-11-22.txt](pi5-hotspot-reconnect-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Hotspot reconnect | 0 | 0 | None recorded |
| [pi5-link-loss-cleanup-2026-11-22.txt](pi5-link-loss-cleanup-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Link loss cleanup | 1 | 0 | None recorded |
| [pi5-network-worker-smoke-2026-11-22.txt](pi5-network-worker-smoke-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | Network worker smoke | 1 | 0 | `shell: unknown command` x2, `Unknown command.` x1 |
| [pi5-package-download-2026-11-22.txt](pi5-package-download-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Package download | 1 | 0 | `Unknown command.` x1 |
| [pi5-peripheral-irqs-2026-11-22.txt](pi5-peripheral-irqs-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Peripheral IRQs | 4 | 0 | None recorded |
| [pi5-pinned-cert-2026-11-22.txt](pi5-pinned-cert-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Pinned TLS certificate enrollment and hostname checks | 1 | 0 | Unenrolled and wrong-name connections were intentionally rejected. |
| [pi5-platform-health-2026-11-22.txt](pi5-platform-health-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Platform health | 0 | 0 | The first RTC read failed validation. The separate device inventory capture records the correction. |
| [pi5-resource-ownership-2026-11-22.txt](pi5-resource-ownership-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Resource ownership | 1 | 0 | None recorded |
| [pi5-rp1-dma-edge-2026-11-22.txt](pi5-rp1-dma-edge-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 DMA edge | 6 | 0 | None recorded |
| [pi5-rp1-dma-setup-2026-11-22.txt](pi5-rp1-dma-setup-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 DMA setup | 2 | 0 | The initial RP1 DMA test reported two setup/readback failures. |
| [pi5-rp1-gpio-2026-11-22.txt](pi5-rp1-gpio-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 GPIO | 1 | 0 | GPIO 27 was unexpectedly rejected. |
| [pi5-rp1-gpio-claims-2026-11-22.txt](pi5-rp1-gpio-claims-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 GPIO claims | 3 | 0 | Reserved-pin tests exercised deliberate GPIO refusals. |
| [pi5-rp1-gpio-loop-2026-11-22.txt](pi5-rp1-gpio-loop-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 GPIO loop | 1 | 0 | Both physical loopback samples reported a signal mismatch. |
| [pi5-rp1-gpio-pads-2026-11-22.txt](pi5-rp1-gpio-pads-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 GPIO pads | 3 | 0 | `Unknown command.` x1 |
| [pi5-rp1-mip-dma-signal-2026-11-22.txt](pi5-rp1-mip-dma-signal-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 MIP DMA signal | 2 | 0 | MIP was observed. DMA setup failed register readback. |
| [pi5-rp1-msix-2026-11-22.txt](pi5-rp1-msix-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 MSI-X | 1 | 0 | Both preflights stopped at bridge validation with an unmapped doorbell. |
| [pi5-rp1-observation-2026-11-22.txt](pi5-rp1-observation-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | RP1 observation | 2 | 0 | None recorded |
| [pi5-safe-reboot-2026-11-22.txt](pi5-safe-reboot-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | Safe reboot | 3 | 0 | `child exit=124` x1, `child exit=130` x1 |
| [pi5-shell-history-2026-11-22.txt](pi5-shell-history-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Shell history | 0 | 0 | None recorded |
| [pi5-shell-streams-2026-11-22.txt](pi5-shell-streams-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Shell streams | 0 | 0 | None recorded |
| [pi5-shell-workflows-2026-11-22.txt](pi5-shell-workflows-2026-11-22.txt) | 2026-11-22 | Pi 5 (header UART) | Unrecorded | Shell workflows | 1 | 0 | `child exit=124` x1, `child exit=130` x1 |
| [pi5-tcp-echo-2026-11-22.txt](pi5-tcp-echo-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | TCP echo | 1 | 0 | None recorded |
| [pi5-text-tools-2026-11-22.txt](pi5-text-tools-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Text tools | 0 | 0 | None recorded |
| [pi5-tls-transcript-2026-11-22.txt](pi5-tls-transcript-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | TLS transcript | 1 | 0 | Altered and unauthenticated handshake cases were intentional negative tests. `Unknown command.` x1 |
| [pi5-trust-time-2026-11-22.txt](pi5-trust-time-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | Trust time | 2 | 0 | The expired-certificate refusal was an intentional negative check. |
| [pi5-udp-echo-2026-11-22.txt](pi5-udp-echo-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | UDP echo | 1 | 0 | None recorded |
| [pi5-usb-inventory-2026-11-22.txt](pi5-usb-inventory-2026-11-22.txt) | 2026-11-22 | Pi 5 (UART profile unrecorded) | Unrecorded | USB inventory | 1 | 0 | None recorded |
| [pi5-data-v4-mount-2026-11-21.txt](pi5-data-v4-mount-2026-11-21.txt) | 2026-11-21 | Pi 5 (header UART) | Unrecorded | Data v4 mount | 1 | 0 | None recorded |
| [pi5-datacheck-2026-11-21.txt](pi5-datacheck-2026-11-21.txt) | 2026-11-21 | Pi 5 (header UART) | Unrecorded | Datacheck | 0 | 0 | None recorded |
| [pi5-heap-resize-2026-11-21.txt](pi5-heap-resize-2026-11-21.txt) | 2026-11-21 | Pi 5 (header UART) | Unrecorded | Heap resize | 1 | 0 | None recorded |
| [pi5-memory-pressure-2026-11-21.txt](pi5-memory-pressure-2026-11-21.txt) | 2026-11-21 | Pi 5 (UART profile unrecorded) | Unrecorded | Memory pressure | 1 | 0 | None recorded |
| [pi5-open-shell-2026-11-21.txt](pi5-open-shell-2026-11-21.txt) | 2026-11-21 | Pi 5 (header UART) | Unrecorded | Open shell | 0 | 0 | None recorded |
| [pi5-startup-v4chk-2026-11-21.txt](pi5-startup-v4chk-2026-11-21.txt) | 2026-11-21 | Pi 5 (header UART) | Unrecorded | Startup v4chk | 1 | 0 | None recorded |
| [pi5-v4-persistence-2026-11-21.txt](pi5-v4-persistence-2026-11-21.txt) | 2026-11-21 | Pi 5 (UART profile unrecorded) | Unrecorded | V4 persistence | 2 | 0 | None recorded |
| [pi5-data-restore-2026-11-15.txt](pi5-data-restore-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Data restore | 1 | 0 | None recorded |
| [pi5-data-v2-io-failure-2026-11-15.txt](pi5-data-v2-io-failure-2026-11-15.txt) | 2026-11-15 | Pi 5 (header UART) | Unrecorded | v2 persistent storage I/O failure investigation | 1 | 0 | A USB I/O failure prevented loading the boot shell and the requested data ELF. `App load failed:` x2 |
| [pi5-environment-exec-2026-11-15.txt](pi5-environment-exec-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Environment exec | 0 | 0 | None recorded |
| [pi5-exec-lookup-2026-11-15.txt](pi5-exec-lookup-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Exec lookup | 0 | 0 | None recorded |
| [pi5-file-publication-2026-11-15.txt](pi5-file-publication-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | File publication | 0 | 0 | None recorded |
| [pi5-file-rename-2026-11-15.txt](pi5-file-rename-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | File rename | 2 | 0 | None recorded |
| [pi5-persistent-directories-2026-11-15.txt](pi5-persistent-directories-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Persistent directories | 2 | 0 | None recorded |
| [pi5-process-control-2026-11-15.txt](pi5-process-control-2026-11-15.txt) | 2026-11-15 | Pi 5 (header UART) | Unrecorded | Process control | 3 | 0 | None recorded |
| [pi5-session-profile-2026-11-15.txt](pi5-session-profile-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Session profile | 0 | 0 | None recorded |
| [pi5-shell-jobs-2026-11-15.txt](pi5-shell-jobs-2026-11-15.txt) | 2026-11-15 | Pi 5 (UART profile unrecorded) | Unrecorded | Shell jobs | 0 | 0 | `child exit=130` x1 |
| [pi5-usb-v2-capacity-2026-11-15.txt](pi5-usb-v2-capacity-2026-11-15.txt) | 2026-11-15 | Pi 5 (header UART) | Unrecorded | USB v2 capacity | 3 | 0 | `Unknown command.` x1 |
| [pi5-user-allocator-2026-11-15.txt](pi5-user-allocator-2026-11-15.txt) | 2026-11-15 | Pi 5 (header UART) | Unrecorded | User allocator | 2 | 0 | `Unknown command.` x1 |
| [pi5-user-memory-2026-11-15.txt](pi5-user-memory-2026-11-15.txt) | 2026-11-15 | Pi 5 (header UART) | Unrecorded | User memory | 2 | 0 | `Unknown command.` x1 |
| [pi5-file-tools-2026-11-14.txt](pi5-file-tools-2026-11-14.txt) | 2026-11-14 | Pi 5 (header UART) | Unrecorded | File tools | 3 | 0 | None recorded |
| [pi5-pipelines-2026-11-14.txt](pi5-pipelines-2026-11-14.txt) | 2026-11-14 | Pi 5 (header UART) | Unrecorded | Pipelines | 4 | 0 | `App load failed:` x1 |
| [pi5-shell-programs-2026-11-14.txt](pi5-shell-programs-2026-11-14.txt) | 2026-11-14 | Pi 5 (header UART) | Unrecorded | Shell programs | 6 | 0 | `App load failed:` x1, `child exit=124` x1 |
| [pi5-stdio-2026-11-14.txt](pi5-stdio-2026-11-14.txt) | 2026-11-14 | Pi 5 (header UART) | Unrecorded | Stdio | 4 | 0 | `App load failed:` x1 |
| [pi5-el0-applications-2026-11-13.txt](pi5-el0-applications-2026-11-13.txt) | 2026-11-13 | Pi 5 (header UART) | Unrecorded | EL0 applications | 7 | 0 | `Unknown command.` x1 |
| [pi5-file-task-io-verified-2026-11-13.txt](pi5-file-task-io-verified-2026-11-13.txt) | 2026-11-13 | Pi 5 (UART profile unrecorded) | Unrecorded | File task I/O verified | 7 | 0 | None recorded |
| [pi5-usb-data-stall-2026-11-13.txt](pi5-usb-data-stall-2026-11-13.txt) | 2026-11-13 | Pi 5 (UART profile unrecorded) | Unrecorded | USB data stall | 0 | 0 | The capture records a USB mass-storage stall. |
| [pi5-usb-data-write-sync-2026-11-13.txt](pi5-usb-data-write-sync-2026-11-13.txt) | 2026-11-13 | Pi 5 (header UART) | Unrecorded | USB data write sync | 0 | 0 | None recorded |
| [pi5-user-shell-2026-11-13.txt](pi5-user-shell-2026-11-13.txt) | 2026-11-13 | Pi 5 (header UART) | Unrecorded | User shell | 5 | 0 | None recorded |
| [pi5-user-tools-2026-11-13.txt](pi5-user-tools-2026-11-13.txt) | 2026-11-13 | Pi 5 (header UART) | Unrecorded | User tools | 14 | 0 | None recorded |
| [pi5-cooperative-tasks-usb-2026-11-12.txt](pi5-cooperative-tasks-usb-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | Cooperative tasks USB | 7 | 0 | None recorded |
| [pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt](pi5-dns-hostname-ping-clean-disconnect-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | DNS hostname ping clean disconnect | 7 | 0 | None recorded |
| [pi5-heap-page-reclamation-2026-11-12.txt](pi5-heap-page-reclamation-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | Heap page reclamation | 5 | 0 | None recorded |
| [pi5-live-session-internet-ping-2026-11-12.txt](pi5-live-session-internet-ping-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | Live session internet ping | 6 | 0 | None recorded |
| [pi5-mmu-usb-protection-2026-11-12.txt](pi5-mmu-usb-protection-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | MMU USB protection | 10 | 0 | None recorded |
| [pi5-timer-irq-usb-2026-11-12.txt](pi5-timer-irq-usb-2026-11-12.txt) | 2026-11-12 | Pi 5 (header UART) | Unrecorded | Timer IRQ USB | 11 | 0 | `Unknown command.` x1 |
| [pi5-dhcp-ack-port-verified-2026-11-11.txt](pi5-dhcp-ack-port-verified-2026-11-11.txt) | 2026-11-11 | Pi 5 (header UART) | Unrecorded | DHCP ACK port verified | 6 | 0 | None recorded |
| [pi5-dhcp-discover-no-rx-2026-11-11.txt](pi5-dhcp-discover-no-rx-2026-11-11.txt) | 2026-11-11 | Pi 5 (header UART) | Unrecorded | DHCP discover no RX | 6 | 0 | Discover was transmitted with no reply captured. `Unknown command.` x1 |
| [pi5-gateway-three-replies-2026-11-11.txt](pi5-gateway-three-replies-2026-11-11.txt) | 2026-11-11 | Pi 5 (header UART) | Unrecorded | Gateway three replies | 7 | 0 | None recorded |
| [pi5-key-install-m3-retry-stop-2026-11-11.txt](pi5-key-install-m3-retry-stop-2026-11-11.txt) | 2026-11-11 | Pi 5 (header UART) | Unrecorded | Key install M3 retry stop | 5 | 0 | The M3 retry stalled during key installation. |
| [pi5-m3-retry-m4-verified-2026-11-11.txt](pi5-m3-retry-m4-verified-2026-11-11.txt) | 2026-11-11 | Pi 5 (header UART) | Unrecorded | M3 retry M4 verified | 5 | 0 | `Unknown command.` x1 |
| [pi5-association-ie-format-stop-2026-11-10.txt](pi5-association-ie-format-stop-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | Association IE format stop | 4 | 0 | Association stopped before the requested IEs could be committed. |
| [pi5-eapol-m3-mic-unwrap-verified-2026-11-10.txt](pi5-eapol-m3-mic-unwrap-verified-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | EAPOL M3 mic unwrap verified | 4 | 0 | None recorded |
| [pi5-external-sae-request-verified-2026-11-10.txt](pi5-external-sae-request-verified-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | External SAE request verified | 3 | 0 | None recorded |
| [pi5-glom-m1-request-ie-stop-2026-11-10.txt](pi5-glom-m1-request-ie-stop-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | Glom M1 request IE stop | 4 | 0 | The run reached EAPOL M1 and stopped while handling request IEs. |
| [pi5-key-data-offline-m4-verified-2026-11-10.txt](pi5-key-data-offline-m4-verified-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | Key data offline M4 verified | 5 | 0 | None recorded |
| [pi5-request-ies-fixed-header-2026-11-10.txt](pi5-request-ies-fixed-header-2026-11-10.txt) | 2026-11-10 | Pi 5 (UART profile unrecorded) | Unrecorded | Request IEs fixed header | 3 | 0 | None recorded |
| [pi5-sae-commit-ack-no-rx-2026-11-10.txt](pi5-sae-commit-ack-no-rx-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | SAE commit ACK no RX | 4 | 0 | The commit command was acknowledged and no peer response was captured. |
| [pi5-sae-confirm-verified-2026-11-10.txt](pi5-sae-confirm-verified-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | SAE confirm verified | 4 | 0 | `Unknown command.` x1 |
| [pi5-sae-hunt-confirm-glom-stop-2026-11-10.txt](pi5-sae-hunt-confirm-glom-stop-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | SAE hunt confirm glom stop | 4 | 0 | The exchange stopped before completing the hunt and confirm sequence. |
| [pi5-sae-no-h2e-advertisement-2026-11-10.txt](pi5-sae-no-h2e-advertisement-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | SAE no H2E advertisement | 2 | 0 | The selected AP did not advertise SAE H2E. `Unknown command.` x1 |
| [pi5-sae-rx-metadata-v1-2026-11-10.txt](pi5-sae-rx-metadata-v1-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | SAE RX metadata v1 | 4 | 0 | None recorded |
| [pi5-station-mode-zero-2026-11-10.txt](pi5-station-mode-zero-2026-11-10.txt) | 2026-11-10 | Pi 5 (header UART) | Unrecorded | Station mode zero | 2 | 0 | Station mode read back as zero during bring-up. `Unknown command.` x2 |
| [pi5-auth-mask-blocked-2026-11-09.txt](pi5-auth-mask-blocked-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Auth mask blocked | 8 | 0 | Firmware event mask readback blocked authentication progress. |
| [pi5-auth-mask-header-2026-11-09.txt](pi5-auth-mask-header-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Auth mask header | 3 | 0 | None recorded |
| [pi5-auth-normalization-2026-11-09.txt](pi5-auth-normalization-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Auth normalization | 3 | 0 | `Unknown command.` x1 |
| [pi5-auth-policy-mismatch-2026-11-09.txt](pi5-auth-policy-mismatch-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Auth policy mismatch | 3 | 0 | Firmware authentication policy readback disagreed with the requested settings. |
| [pi5-chip-id-and-usb-descriptors-2026-11-09.txt](pi5-chip-id-and-usb-descriptors-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Chip id and USB descriptors | 3 | 0 | `Unknown command.` x1 |
| [pi5-cold-wifi-and-dma-preflight-2026-11-09.txt](pi5-cold-wifi-and-dma-preflight-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Cold wifi and DMA preflight | 0 | 0 | None recorded |
| [pi5-erom-size-field-rejection-2026-11-09.txt](pi5-erom-size-field-rejection-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | EROM size field rejection | 3 | 0 | EROM parsing stopped at a rejected size field. |
| [pi5-firmware-first-transfer-failure-2026-11-09.txt](pi5-firmware-first-transfer-failure-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Firmware first transfer failure | 3 | 0 | The first firmware transfer failed before startup. |
| [pi5-firmware-startup-verified-2026-11-09.txt](pi5-firmware-startup-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Firmware startup verified | 3 | 0 | None recorded |
| [pi5-firmware-upload-verified-2026-11-09.txt](pi5-firmware-upload-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Firmware upload verified | 3 | 0 | None recorded |
| [pi5-first-upload-r5-out-of-range-2026-11-09.txt](pi5-first-upload-r5-out-of-range-2026-11-09.txt) | 2026-11-09 | Pi 5 (UART profile unrecorded) | Unrecorded | First upload R5 out of range | 0 | 0 | The first upload stopped with an out-of-range R5 response. |
| [pi5-h2e-verified-2026-11-09.txt](pi5-h2e-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | H2E verified | 7 | 0 | `Unknown command.` x1 |
| [pi5-p256-verified-2026-11-09.txt](pi5-p256-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | P-256 verified | 7 | 0 | `Unknown command.` x1 |
| [pi5-sae-verified-2026-11-09.txt](pi5-sae-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | SAE verified | 8 | 0 | `Unknown command.` x1 |
| [pi5-usb-fat-and-ring-wrap-2026-11-09.txt](pi5-usb-fat-and-ring-wrap-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | USB FAT and ring wrap | 3 | 0 | None recorded |
| [pi5-wifi-auth-foundation-verified-2026-11-09.txt](pi5-wifi-auth-foundation-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Wifi auth foundation verified | 5 | 0 | None recorded |
| [pi5-wifi-control-verified-2026-11-09.txt](pi5-wifi-control-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Wifi control verified | 3 | 0 | None recorded |
| [pi5-wifi-cores-800k-ram-2026-11-09.txt](pi5-wifi-cores-800k-ram-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Wifi cores 800k ram | 3 | 0 | None recorded |
| [pi5-wifi-prepare-verified-2026-11-09.txt](pi5-wifi-prepare-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Wifi prepare verified | 3 | 0 | None recorded |
| [pi5-wifi-scan-wpa3-hotspot-2026-11-09.txt](pi5-wifi-scan-wpa3-hotspot-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | Wifi scan WPA3 hotspot | 3 | 0 | `Unknown command.` x1 |
| [pi5-wlan-selected-usb-dma-pass-2026-11-09.txt](pi5-wlan-selected-usb-dma-pass-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | WLAN selected USB DMA pass | 1 | 0 | None recorded |
| [pi5-wpa3-target-verified-2026-11-09.txt](pi5-wpa3-target-verified-2026-11-09.txt) | 2026-11-09 | Pi 5 (header UART) | Unrecorded | WPA3 hotspot selection and authentication preflight | 5 | 0 | None recorded |
| [pi5-usb-discovery-2026-11-08.txt](pi5-usb-discovery-2026-11-08.txt) | 2026-11-08 | Pi 5 (header UART) | Unrecorded | USB discovery | 0 | 0 | None recorded |
<!-- verify-proof:end -->

<details>
<summary>Earlier session notes</summary>

On December 12, 2026, the Pi 5 booted the full-distribution A/B image from
a SanDisk Cruzer Blade. The capture begins at the shell from the initial
A boot and includes the subsequent firmware logs. The signed A-to-B
commit, ordinary B reboot, B-to-A trial, and physical watchdog fallback
to B all passed. The replay verifier counted nine PASS lines, five v7
integrity checkpoints, and zero issues. Four NUL bytes at reset boundaries
were removed from the archived text.
[Release acceptance capture](pi5-release-acceptance-2026-12-12.txt)

The subsequent slot B cold boot passed eight assertions and two v7
checkpoints with zero replay issues. Three NUL bytes were removed from
the archived text. [Slot B cold-boot capture](pi5-slot-b-cold-boot-2026-12-12.txt)

The automatic health-check capture starts at the slot B recovery monitor.
The Pi rejected a signed candidate with an invalid `HELLO.ELF` and returned
to B at sequence 2. It then automatically committed the healthy signed
candidate to A at sequence 3 and booted A again with `tryboot=0`. The replay
counted nine PASS lines, four v7 integrity checkpoints, and zero issues.
All four sentinel reads matched. The archive removes four NUL reset bytes
and trims trailing whitespace.
[Automatic trial health capture](pi5-automatic-trial-health-2026-12-12.txt)

The Pi ran `TCPSRV.ELF` on port 7000 over the direct cable at
`192.0.2.2/30`. A Windows client connected, sent 18 bytes, received the
same bytes back and the server closed cleanly. The run exposed a port-reuse
defect for a second server within TIME-WAIT. After the fix, two servers ran
back to back on port 7000 and both echoed, with two connections in
TIME-WAIT at once. Ethernet claims, storage and `/data` checked clean
afterward. [TCP server capture](pi5-tcp-server-2026-11-29.txt)

The Pi reported worker syscall mask `0xf` and both timer checks exited
successfully. The exec and policy checks reached the two-second batch
limit. IRQ routes, stacks, handles and storage checks passed afterward.
[Partial worker syscall capture](pi5-scalar-syscalls-partial-2026-11-28.txt)

The primary and all three workers passed 16 direct physical allocation
rounds with the write-back heap enabled. Each worker released all 64 runs.
Allocator usage returned to 28 pages, and timer and storage checks passed.
[Shared allocator capture](pi5-shared-pmm-2026-11-28.txt)

Each of two 250 ms sleeps used one idle deadline IRQ and suppressed 25
periodic ticks. The 75 ms user timer and concurrent waiters passed. The
largest comparator-to-handler delay was 369 ticks at 54 MHz, about 6.8 µs.
[Idle deadline capture](pi5-idle-deadlines-2026-11-28.txt)

Each of the Pi's three secondary CPUs delivered 67 local EL0 timer
expiries with zero watchdog stops. Four spin processes overlapped, an EL0
fault stayed contained, and the timer routes and stacks were released.
[Worker timer capture](pi5-worker-timers-2026-11-28.txt)

The Pi enabled the write-back heap and separate non-cacheable DMA pool.
The cache benchmark, both RP1 DMA modes, GEM loopback and USB reads passed.
The existing v5 volume mounted at generation 5 with both banks valid.
[Write-back heap capture](pi5-writeback-heap-2026-11-28.txt)

The Pi booted its USB drive with kernel text and both caches enabled after
the USB port wait update. It launched the EL0 shell, passed read-only storage
checks, and mounted the newest v5 bank. Both banks validated.
[Write-back kernel text capture](pi5-cached-text-usb-2026-11-28.txt)

The Pi booted with write-back EL0 memory, passed the mixed SMP batch,
demand paging and core IPC checks, and reclaimed all 1,024 EL0 pages.
Cached RP1 DMA, USB reads and both v5 bank checks also passed.
[Write-back EL0 capture](pi5-cached-user-2026-11-28.txt)

The legacy app and both segmented ELF checks passed on the Pi with
`wb-user`. The shell reaped all nine children and the EL0 pool returned to
1,024 free pages. [Segmented ELF capture](pi5-segmented-elf-2026-11-28.txt)

The Pi retired all 15 assigned ASIDs after four concurrent heap checks
and eight image replacements. The switch benchmark took 38,138 ticks
with full invalidation and 16,792 ticks with tags. The global remap and
storage checks passed. [ASID capture](pi5-asids-2026-11-28.txt)

Three `membench` runs passed on the Pi. The page copy and fill checks
released both scratch pages every time. The legacy firmware supplied the
DTB at `0x200000` and OurOS reported it at `0x02000000` after relocation.
[Memory and DTB capture](pi5-memory-benchmark-dtb-2026-11-28.txt)

A later header-profile boot loaded the DTB directly at `0x02000000`,
enabled the MMU, mounted v5 `/data` with two valid banks and reached the
EL0 shell. [Firmware DTB placement](pi5-firmware-dtb-high-2026-11-29.txt)

The Pi ran four simultaneous EL0 slices across the boot CPU and three
workers. The spin programs reached the expected timeout and the monitor
released the SGI routes and secondary stacks. [Four-CPU capture](pi5-four-cpu-el0-2026-11-28.txt)

Phase 65 imported a v4 archive into an empty v5 volume on the spare Pi
drive. After physical power removal it recovered generation 4 and checked
both imported files and the last committed test value. A new write committed
generation 5 with both banks valid. [Phase 65 capture](pi5-storage-migration-power-cut-2026-11-27.txt)

Phase 63 passed simultaneous EL0 execution on three workers, demand paging,
all five remap stages on four cores, and two cached RP1 DMA transfers.
The multicore shell reaped all 23 children. Open files returned to zero,
resource claims returned to 8/16, and USB and `/data` checks passed.
[Phase 63 capture](pi5-core-smp-vm-dma-2026-11-27.txt)

Phase 62 confirmed the direct-cable `192.0.2.2/30` lease and ARP claim
on the Pi. Windows logged three distinct T1 renewal requests and ACKs
25 seconds apart. [Phase 62 capture](pi5-wired-dhcp-bound-2026-11-27.txt)

Phase 61 booted and timed out after three DHCP Discover attempts. Ctrl+C
returned from the wait, renewal was refused without a lease, and shutdown
restored the Ethernet claims. The Windows ping result has no matching Pi
address evidence. [Phase 61 capture](pi5-wired-renewal-timeout-2026-11-27.txt)

Phase 60 passed the EL0 network DMA cleanup regression and saw non-DHCP
LAN traffic. No OFFER or ACK was observed. The Windows ping targeted the
laptop address. [Phase 60 capture](pi5-wired-cleanup-2026-11-27.txt)

Phase 59 observed three completed DHCP Discover transmissions, zero
received frames, and an EL0 resource-accounting failure during DHCP
teardown. Storage checks and the final resource claim count passed.
[Phase 59 Pi and Windows capture](pi5-wired-dhcp-timeout-2026-11-27.txt)

Phase 58 verified cancellation and Ethernet resource cleanup. The router
trial recorded one completed transmission before shutdown and left the
OFFER and ACK unverified. [Phase 58 Pi capture](pi5-wired-dhcp-probe-2026-11-27.txt)

Phase 57 matched all three UDP probes on their first attempts without
repeats or queue drops, then passed the 16 KiB TCP half-close. GEM and
DMA frame counts matched and the Ethernet resource claims were released.
[Phase 57 Pi and Windows capture](pi5-gem-tx-ring-2026-11-27.txt)

Phase 56 matched all three UDP probes on their first attempts. Windows
received three distinct requests and logged twelve echoes in total.
The Pi counted two mismatched replies and five full-queue drops.
[Phase 56 Pi and Windows capture](pi5-udp-probes-2026-11-27.txt)

Phase 55 recorded one carrier loss and one recovery, followed by a full
16 KiB TCP half-close. Both transports advanced to generation 2. The
UDP echo in the same capture timed out.
[Phase 55 recovery and TCP capture](pi5-ethernet-recovery-2026-11-27.txt)

The first Phase 55 run passed the wired UDP echo and resource cleanup.
The TCP child reached its process deadline and the capture shows one
transport generation. [Initial Phase 55 Pi and Windows capture](pi5-ethernet-recovery-initial-2026-11-26.txt)

Phase 54 passed its idle session, checked-output and network permission
tests on the Pi. The wired traffic counters have a separate acceptance run.
[Phase 54 Pi netstat capture](pi5-netstat-idle-2026-11-26.txt)

Phase 53 passed the wired TCP half-close test. Windows received the
client FIN and sent a final reply. The Pi read the reply before EOF,
and both sides reported the same SHA-256 for 16,384 bytes.
[Phase 53 wired TCP half-close capture](pi5-tcp-half-close-2026-11-26.txt)

Phase 52 passed the direct Ethernet TCP echo. The Pi and Windows
reported the same SHA-256 for 16,384 bytes, and the Pi app exited cleanly.
[Phase 52 wired TCP capture](pi5-tcp-deadlines-2026-11-26.txt)

Phase 51 passed the direct Ethernet UDP echo twice on the Pi.
Windows sent a nine-byte reply and OurOS matched the datagram.
[Phase 51 wired UDP capture](pi5-socket-readiness-udp-2026-11-26.txt)

Phase 50 passed timer ownership, exec cleanup, a 75 ms one-shot, fault
and timeout cleanup, and service restart. The timer count returned to
zero after shutdown. USB and both v5 data banks passed.
[Phase 50 capture](pi5-user-timers-2026-11-26.txt)

Phase 49 passed the process-history ABI check and kept the PID across
an image replacement. The capture shows exit, fault, cancellation,
timeout, and successful reaping. The monitor kept 32 of 34 records.
The Pi returned to two allocated pages, eight resource claims, and zero
open files. USB storage and both data banks passed.
[Phase 49 capture](pi5-process-events-2026-11-26.txt)

Phase 48 passed the system statistics ABI check and three piped timer
samples on the Pi. Each sample delivered 26 timer interrupts. The
worker report showed two ready and one parked, then zero after shutdown.
The Pi returned to two allocated pages, eight resource claims, and
zero open files. USB and both v5 banks passed.
[Phase 48 capture](pi5-system-stats-2026-11-26.txt)

Phase 47 allocated a five-page run below 4 GiB, trimmed it to two
pages at the same address, and freed the rest. The physical memory
layout returned to its starting state. All three SMP workers released
their leases and shut down. The Pi returned to two allocated pages and
eight resource claims. USB storage and both v5 banks passed.
[Phase 47 capture](pi5-page-placement-2026-11-26.txt)

Phase 46 passed four rounds with three workers and two rounds with one
worker parked. Workers released all 64 grants. The 32-job queue, timer,
USB read test and both v5 banks passed. A UART receive error interrupted
the shutdown sequence before the final CPU and allocator readings.
[Phase 46 capture](pi5-smp-page-leases-2026-11-26.txt)

Phase 45 passed the lock timeout check, shared queues, cancellation
and queue reuse, and remapping with parked and fault-parked workers.
The 256-job queue was split 86/85/85 across the three workers.
The timer, USB reads, and both v5 banks passed. The final shutdown
and allocation snapshots are included in the Phase 46 procedure.
[Phase 45 capture](pi5-smp-work-queue-2026-11-26.txt)

Phase 44 passed all four TLB acknowledgements and all five remap
stages on the Pi. The three workers were online. The park command
with an uppercase `0X` prefix was rejected, so Phase 45 includes the
parked and fault-parked cases and the final cleanup checks.
[Phase 44 capture](pi5-smp-page-remap-2026-11-26.txt)

Phase 43 verified the targeted and broadcast IPIs, timer delivery
with zero unexpected IRQs, SGI claim release, and secondary shutdown.
The Pi returned to two allocated pages and eight resource claims.
USB reads passed and v5 generations 41 and 40 were valid. Physical
TLB verification is included in the Phase 44 procedure.
[Phase 43 capture](pi5-interprocessor-irqs-2026-11-26.txt)

Phase 42 passed same-boot resume after a test exception and an explicit
park. All six checksum batches matched. Cancellation succeeded and
all three secondary cores powered down. Allocations returned to two
pages, USB reads passed, and v5 generations 41 and 40 were valid.
[Phase 42 capture](pi5-worker-recovery-2026-11-26.txt)

Phase 41 brought up all three secondaries, ran checksum jobs, and isolated
the breakpoint test. A subsequent firmware restart stayed pending at
affinity `0x100`, so the kernel retained one stack page. USB reads and both
v5 banks passed. [Phase 41 capture](pi5-secondary-cores-2026-11-26.txt)

Phase 40 passed irreversible process restrictions, inheritance through
spawn and exec, and restricted pipeline output. The service rejected
descriptor transfers and answered plain IPC before and after restart.
Final checks showed no listeners or open files and valid v5 generations
41 and 40. [Phase 40 capture](pi5-process-permissions-2026-11-26.txt)

Phase 39 passed all eleven process rows, three service echoes, dependent
shutdown, and an independent service restart with a new PID. Final checks
showed zero listeners and open files, and verified v5 generation 41.
[Phase 39 capture](pi5-services-2026-11-26.txt)

Phase 38 passed the event-wait and concurrent echo checks. Each shell
collected every child. Shutdown released the listener and all handles,
and the Pi confirmed v5 generation 41. [Phase 38 capture](pi5-event-wait-2026-11-26.txt)

Phase 37 passed the named IPC tests with all seven children reaped.
The supervised echo service answered from the shell and again from the
monitor. Shutdown left zero listeners and file handles, and the Pi
verified v5 generation 41. [Phase 37 capture](pi5-named-ipc-2026-11-26.txt)

Phase 36 passed both VM checks and sent 16,001 mapped bytes through a pipe
with the expected SHA-256. The Pi reaped all 10 children, left zero open
files, and verified v5 generation 41. [Phase 36 capture](pi5-file-mappings-2026-11-26.txt)

Phase 35 verified the seven-stage binary transfer, eight process rows, and
four-job cancellation and collection. The Pi reaped all 23 children, left
zero open files, and confirmed the mounted v5 generation 41.
[Phase 35 capture](pi5-process-capacity-2026-11-25.txt)

Phase 34 verified a 30-to-120 tick split before and after swapping the two
jobs' priorities. The manual nested terminal test accepted `terminal-ok`.
Both applications exited with code zero. [Phase 34 capture](pi5-scheduling-2026-11-25.txt)

Phase 33 verified nested process ownership, collection, slot reuse, and
redirected input on the SanDisk at v5 generation 41. The interactive reader
printed its prompt and returned exit 2. Phase 34 verified the input retest.
[Phase 33 capture](pi5-process-trees-2026-11-25.txt)

Phase 32 verified named-app install, upgrade, rollback, and uninstall,
plus signed repository installation and dependency upgrade on the current
SanDisk. The Pi remounted generation 26 after the power cycle and ran
both installed apps. Cleanup finished with zero open files at generation 41.
[Phase 32 capture](pi5-storage-apps-2026-11-24.txt)

Phase 31 verified path history and recovery from generation 5.
The Pi selected generation 7 after the watchdog reboot.
[v5 file recovery capture](pi5-v5-file-recovery-2026-11-24.txt)

Phase 30 passed the Core OS check with all seven children reaped.
The supervised service restarted once, retained PID 12 across shell
sessions and advanced its heartbeat from 22 to 63 during the
four-stage pipeline check. Shutdown returned to zero open handles,
and the USB and mounted-data checks passed. [Core OS capture](pi5-core-os-2026-11-24.txt)

Phase 29 streamed 16 KiB through three pipe rings on the Pi. All four
children were reaped, both reader and writer waits occurred, and
file, UART, and storage checks passed. [Pipeline capture](pi5-pipe-chain-2026-11-24.txt)

Phase 28 passed handle duplication, access reduction, append control,
close-on-exec and inventory. The test also passed its intentional failed
`exec` case, retained redirected stdout through the successful `exec`,
and returned to zero open handles. [Descriptor capture](pi5-descriptors-pass-2026-11-24.txt)

Phase 27 passed the six file-handle checks and the shell append test.
The append hash matched, all five children were reaped, and the
monitor reported zero open handles. [File-handle capture](pi5-file-handles-pass-2026-11-24.txt)

Phase 26 passed archive creation, member listing, validation, binary
extraction, and tree comparison. All seven children were collected,
and serial, USB, and mounted-data checks passed.
[Archive tools capture](pi5-archives-pass-2026-11-24.txt)

Phase 25 matched the four text output hashes and the expected fruit
counts. Both pipeline stages exited with code 0, and UART, resource
and storage checks passed. [Text pipeline capture](pi5-text-pipelines-pass-2026-11-24.txt)

Phase 24 verified all five WAV edits by hash. The UART reported zero
framing, parity, break, and overrun errors during the run, and the
resource and storage checks passed.
[Batch verification capture](pi5-serial-batch-pass-2026-11-24.txt)

Phase 23 verified stereo tone generation, gain, and downmix. The
transcript shows altered trim and join input paths and a fade command
with missing output redirection. USB and mounted data checks passed.
[WAV and serial capture](pi5-wav-serial-retest-2026-11-24.txt)

Phase 22 passed three ordered-load and ordered-store tests, displayed the
media device inventory, read the RTC alarm state, and generated and analyzed
a PCM WAV file. USB storage and the mounted data bank passed afterward.
[Media and CPU capture](pi5-media-pass-2026-11-24.txt)

Phase 21 listed four CPU affinities, read all PSCI states and reported
L1 through L3 cache geometry. The exclusive-load test halted in the
uncached profile. [CPU diagnostics and abort capture](pi5-cpu-atomic-abort-2026-11-24.txt)

Phase 20 verified the RTC write and UTC sync, read the throttle flags,
and remounted the same data generation after the halt request. Both
alarm queries returned an invalid firmware response.
[RTC and power capture](pi5-rtc-power-2026-11-24.txt)

The PCIe commands reported the expected external and RP1 device-tree
windows. USB readback and the mounted data check both passed.
[PCIe inventory capture](pi5-pcie-inventory-pass-2026-11-24.txt)

Windows reached the configured wired address `192.0.2.6/30`, received
six 512-byte pings with zero loss, and learned the Pi's MAC address.
The hardware resource and storage checks passed afterward.
[Wired IPv4 configuration capture](pi5-ethernet-address-pass-2026-11-24.txt)

`TCPCHK.ELF` and the Windows server reported the same SHA-256 for a
16,384-byte wired TCP echo on port 4041.
[Wired TCP capture](pi5-ethernet-tcp-pass-2026-11-24.txt)

`UDPCHK.ELF` exchanged a nine-byte datagram with Windows over Ethernet
at 100 Mbps. The earlier command targeted port 4. The echo listener
was on port 4040. Ethernet cleanup returned to eight resource claims,
and the USB and data checks passed. [Wired UDP capture](pi5-ethernet-udp-pass-2026-11-24.txt)

The Pi passed two wired IPv4 echo exchanges at 100 Mbps. It returned
to eight resource claims and passed the USB and data checks.
[Wired IPv4 capture](pi5-ethernet-ipv4-pass-2026-11-24.txt)

The Pi exchanged ARP frames with Windows over the 100 Mbps cable and
reported the adapter's MAC `20-7B-D5-1A-C0-91`. Releasing Ethernet
returned to eight resource claims and the storage checks passed.
[Successful cable ARP capture](pi5-ethernet-arp-pass-2026-11-24.txt)

The PHY responded while held, but link negotiation remained pending.
`etharp` stopped before the DMA test. The Pi returned to eight claims
and passed USB and data checks. [Pending link capture](pi5-ethernet-link-pending-2026-11-24.txt)

`etharp` resolved a 100 Mbps link with Windows at the test address,
then stopped during MAC setup. PHY release returned the Pi to eight
claims, with USB and data checks passing. [ARP setup capture](pi5-ethernet-arp-setup-2026-11-24.txt)

`ethloop` passed three times. The Pi returned to eight resource claims,
reproduced the prior USB hash and mounted `/data` at generation 1.
[GEM loopback capture](pi5-ethernet-loopback-2026-11-24.txt)

`ethup` held the PHY out of reset until auto-negotiation completed.
Windows reported `Ethernet 3` up at 100 Mbps. After `ethdown`, the Pi
returned to eight claims, reproduced the USB hash, and reported valid
`/data` generation 1. [Ethernet link capture](pi5-ethernet-link-2026-11-24.txt)

PHY reset released the onboard Ethernet PHY long enough to read its ID
`0x600d84a2`. The next probe got no reply after the diagnostic restored
GPIO32. USB storage and `/data` passed. [Ethernet reset capture](pi5-ethernet-phy-reset-2026-11-24.txt)

The Pi read GEM ID `0x00070109` but received no PHY reply on three
attempts. The temporary GEM claim was released and USB and `/data`
checks passed. [Ethernet probe capture](pi5-ethernet-mdio-no-reply-2026-11-24.txt)

The Pi passed the microSD single read, eight-sector head scan, and two
tail scans at capacity minus eight sectors. Both tail hashes matched.
Host power, clock, and pin selection returned to baseline. The USB
read and `/data` generation 1 checks passed. [microSD tail capture](pi5-microsd-tail-2026-11-24.txt)

The Pi completed one microSD sector read. `restore_mask=0x02` isolated
the failure to the host-control and power register word. The subsequent
probe showed the host power and clock off. USB reads and `/data`
generation 1 passed. [Host-control capture](pi5-microsd-control0-restore-2026-11-24.txt)

The spare card returned CMD17 transfer completion. The diagnostic kept
the SD controller claimed because it could not verify the restore. The
USB storage read passed and `/data` stayed at generation 1.
[CMD17 and host restore capture](pi5-microsd-cmd17-restore-2026-11-24.txt)

Inserting a spare microSD changed the active-low card-detect GPIO from
1 to 0 while SDHCI's presence bit stayed set and its power and card clock
were off. USB storage still passed and `/data` stayed at generation 1.
[microSD card-detect capture](pi5-microsd-card-detect-2026-11-24.txt)

With a keyboard attached, the Pi mounted `/boot` from usb1 and `/data`
at generation 1. It identified the keyboard on usb0 port 2 and read HID
usages `0x04` and `0x0c` on successive tests. The storage read passed and
the SDHCI controller reported a stable inserted card with its power and
clock controls off. [Keyboard and SD host capture](pi5-usb-keyboard-live-sd-host-2026-11-24.txt)

Both RP1 USB controllers reported connected devices. Boot storage had
selected the accessory on usb0, left `/boot` unmounted and retained the
usb0 claim. [USB boot selection capture](pi5-usb-accessories-boot-selection-2026-11-24.txt)

The recovery image booted and retained the USB drive and v5 generation 1.
The storage controller's spare USB2 port had a connection change but showed
no device when sampled. [USB port capture](pi5-usb-keyboard-port-2026-11-24.txt)

Three USB inventories matched across two 512-sector reads. The Pi
reported the SanDisk BOT endpoints and retained eight hardware claims
and `/data` generation 9. [USB inventory capture](pi5-usb-inventory-2026-11-22.txt)

GPIO 17 and 27 each passed the `010` input-pull test and restored their
pad and claim. USB storage, eight claims and generation 9 passed.
[GPIO pad capture](pi5-rp1-gpio-pads-2026-11-22.txt)

Both physical GPIO loopback attempts reported a signal mismatch and
restored both pins and claims. USB reads passed and data generation 9
was preserved. [GPIO loopback capture](pi5-rp1-gpio-loop-2026-11-22.txt)

GPIO 27 read back, GPIO 28 returned usage, and reserved GPIO 0 and 14
refused the test. GPIO 17 passed twice and returned to its original
configuration. Eight claims, USB reads and `/data` generation 9 passed.
[GPIO ownership capture](pi5-rp1-gpio-claims-2026-11-22.txt)

The Pi read GPIO 0, 14, 15 and 17. GPIO 27 was unexpectedly rejected.
The PCIe link was active, the root port reported bus numbers `0/0/0`,
and the doorbell reported unmapped. USB readback and generation 9 passed.
[GPIO readback capture](pi5-rp1-gpio-2026-11-22.txt)

Both endpoint MSI-X preflights reported an unmapped MIP doorbell and
stopped at bridge validation. The 512-sector USB read passed, both
resource reports showed six claims and `/data` stayed at generation 9.
[MSI-X preflight capture](pi5-rp1-msix-2026-11-22.txt)

The Pi passed two RP1 DMA copies with guard and cleanup checks, and
two synthetic GIC edges with one deferred callback each. USB storage,
six resource claims and data generation 9 were preserved.
[DMA and edge IRQ capture](pi5-rp1-dma-edge-2026-11-22.txt)

The Pi verified the MIP doorbell and 64-vector range. The DMA setup
failed on register `0x390`, which returned `0x07c08004` after
a zero write. IRQ, USB storage and data generation 9 were preserved.
[MIP and DMA diagnostic capture](pi5-rp1-mip-dma-signal-2026-11-22.txt)

The first RP1 DMA copy build reported a setup/readback error twice.
It released its claims on both runs. The following IRQ and USB storage
checks passed, and data generation stayed at 9.
[RP1 DMA setup capture](pi5-rp1-dma-setup-2026-11-22.txt)

The Pi reported the live RP1 IRQ settings and DMA window before and
after a passing 512-sector storage read. The mounted data generation
and six resource claims were preserved. [RP1 capture](pi5-rp1-observation-2026-11-22.txt)

The Pi handled three peripheral IRQ probes and returned the same six
hardware claims each time. Data generation 9 and the serial shell
remained available. [Resource ownership capture](pi5-resource-ownership-2026-11-22.txt)

The corrected RTC read advanced from 25 to 33 seconds. The Pi listed
46 SoC children, resolved USB and Ethernet device paths, and printed
the live header-console address. UTC and data generation 9 were unchanged.
[Device inventory capture](pi5-device-inventory-2026-11-22.txt)

The Pi returned 41.9 °C and zero firmware throttling flags. UTC and
the mounted data generation were unchanged. The original RTC read
failed validation. The corrected driver passed in the capture above.
[Platform health capture](pi5-platform-health-2026-11-22.txt)

The Pi verified `cmp` for matching files and a mismatch at byte 4, and
`hexdump` for a three-byte range starting at offset 1.
[Binary tools capture](pi5-binary-tools-2026-11-22.txt)

The Pi found both nested text files and counted the seven bytes written
to them. Both commands exited with code 0.
[Directory tools capture](pi5-directory-tools-2026-11-22.txt)

The Pi listed numbered shell history, replayed a pipeline with `!!`
and an earlier command with `!1`, then cleared the history.
[Shell history capture](pi5-shell-history-2026-11-22.txt)

The Pi passed shell redirection and two-stage pipelines. Both pipelines
exited with code 0, and the shell printed `1 3 17` and `streams-ok`.
[Shell streams capture](pi5-shell-streams-2026-11-22.txt)

The Pi passed `grep`, `wc`, and `head` from the serial shell. Both
direct input and a pipeline returned `1 3 17` with exit code 0.
[Text tools capture](pi5-text-tools-2026-11-22.txt)

The Pi saved and installed a 512-byte ELF served by Windows over pinned
TLS. It refused the duplicate download and ran the managed app with
exit code 0. [Package download capture](pi5-package-download-2026-11-22.txt)

The Pi and Windows passed a live 9-byte TLS 1.3 encrypted echo. Windows
verified client Finished, and the Pi exited with code 0 and restored
app resources. [Live test result](../docs/tls-live.md#local-verification)

The Pi passed the enrolled OpenSSL TLS 1.3 transcript with code 0.
Unenrolled, wrong-name, changed ClientHello and changed Finished cases
returned code 1 with resources restored. [Pi TLS transcript capture](pi5-tls-transcript-2026-11-22.txt)

With UTC set, the Pi rejected the demo certificate before pin enrollment,
passed it with exit code 0 after enrollment, rejected the wrong DNS name,
and cleared its trust anchors. [Pi certificate capture](pi5-pinned-cert-2026-11-22.txt)

Operator-set UTC advanced on the Pi, the EL0 clock test exited with code
0, and trust preflight accepted the valid window and rejected the expired
one. [Pi UTC and trust capture](pi5-trust-time-2026-11-22.txt)

The Pi and a Windows PC echoed a 16 KiB file over TCP. Both reported
the same SHA-256 and `TCPCHK.ELF` exited with code 0.
[Pi and Windows capture](pi5-tcp-echo-2026-11-22.txt)

The Pi and a Windows PC exchanged a 10-byte UDP datagram over the local
Wi-Fi network. `UDPCHK.ELF` verified the echoed payload and exited with
code 0. [Pi and Windows capture](pi5-udp-echo-2026-11-22.txt)

The corrected Pi build passed shell help, two-job control, terminal handoff,
command lists and `source`. The watchdog reboot remounted USB storage, retained
generation 14 and the saved file's SHA-256, and passed the timer test.
[Passing capture](pi5-safe-reboot-2026-11-22.txt) · [First capture](pi5-shell-workflows-2026-11-22.txt)

The Pi delivered two BCM compare interrupts and ran two deferred callbacks.
The periodic timer, EL0 preemption, FAT reads and snapshot bank checks passed.
[Peripheral IRQ capture](pi5-peripheral-irqs-2026-11-22.txt)

The Pi distinguished a full private quota from fragmentation and recovered
all private pages. The physical-page, kernel heap and file-handle counts
matched before and after. [Memory pressure capture](pi5-memory-pressure-2026-11-21.txt)

The installed 10,664-byte ELF still ran after a power cycle on the SanDisk
drive. The 16 KiB file retained its SHA-256 and the mounted generation
remained 14. Windows verified the earlier generation 10 serial export.
[Pi persistence capture](pi5-v4-persistence-2026-11-21.txt)

The Pi passed `HEAPCHK.ELF resize` with child exit 0. The test checks
in-place growth, preserved contents, zeroed new bytes and tail-page
reclamation. [Pi capture](pi5-heap-resize-2026-11-21.txt)

The open-ended shell responded after idling, gave another prompt after each
Ctrl+C, and exited with code 0 and resource cleanup. [Pi capture](pi5-open-shell-2026-11-21.txt)

The SanDisk v4 volume passed `datacheck` on the Pi. Both generations were
valid and generation 11 matched the mounted filesystem. [Pi capture](pi5-datacheck-2026-11-21.txt)

The SanDisk boots directly into the EL0 shell, `df /data` reports v4,
and `exit` returns to the monitor. `V4CHK.ELF` passes its 16 KiB file
checks with exit 0 and restored resources. [Pi capture](pi5-startup-v4chk-2026-11-21.txt)

The [v4 mount capture](pi5-data-v4-mount-2026-11-21.txt) shows the SanDisk
Cruzer Blade, a read-only FAT boot mount, the v4 data partition and a successful
`DF.ELF` run with restored resources. It records a manual boot.

The latest [shell-job excerpt](pi5-shell-jobs-2026-11-15.txt) verifies one
background SPIN child, responsive parent input/echo, stop/collection with 130,
an empty job record and shell exit with code 0/resources restored. Its scope
does not include fg/bgio or reboot/power-loss behavior.

The latest [process-control capture](pi5-process-control-2026-11-15.txt) passes
PS check (12 children collected) and the interactive stop/start demo, with
code 0 and resources restored. Shell jobs use that foundation; their narrower
physical evidence is recorded above.

The latest [byte-allocator capture](pi5-user-allocator-2026-11-15.txt) passes
HEAPCHK and HEAPDEMO with code 0, zero live pages and restored resources.
Its scope is these two runs. The earlier
[dynamic-page capture](pi5-user-memory-2026-11-15.txt) passes MEMCHK and MEMDEMO.
The [current status](../docs/os-status.md) links earlier MMU, timer, process,
filesystem and networking evidence and tracks the remaining implementation.

Original PuTTY screenshots supplied by the project author on 8 November 2026.
They are preserved unchanged and displayed in the main README.

| File | Evidence |
| --- | --- |
| [15:43:10](Screenshot%202026-11-08%20154310.png) | Firmware UART setup, board revision and image loading |
| [15:43:52](Screenshot%202026-11-08%20154352.png) | OurOS banner, EL2 entry, EL1 execution and monitor startup |
| [15:44:07](Screenshot%202026-11-08%20154407.png) | Commands, advancing uptime, echo, CPU ID and expected RAM-discovery limitation |
| [17:41:24](Screenshot%202026-11-08%20174124.png) | Physical RAM discovery, page patterns, allocations and double-free rejection |
| [18:14:54](Screenshot%202026-11-08%20181454.png) | MB/MiB summaries and real-board RAMFS write/list/read/navigation |

The timestamp labels come from the filenames; they are not independently
verified measurement timestamps. The GIF in `docs/assets/` is a separately
labelled illustration. See [the verification record](../docs/pi5-hardware-verification.md)
for the tested setup and remaining limits.

</details>
