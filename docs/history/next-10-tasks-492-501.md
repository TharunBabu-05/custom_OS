# Tasks 492–501 — Networking and transport security

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

| Task | Implementation and local verification |
| --- | --- |
| 492 | Partial. The existing VirtIO and HTTPS resolver paths retry truncated DNS replies over TCP. The DNS self-test now checks truncation and transaction-ID validation, and QEMU reports CNAME hops. The forced-truncation QEMU DNS fixture passed. Raw Wi-Fi monitor DNS fallback remains open. |
| 493 | Implemented in the certificate validators. Pinned and CA-chain validation share strict DNS SAN matching, including single-label wildcards. The OpenSSL chain fixture accepted a matching wildcard and rejected multi-label, bare-suffix, wrong-name, expired, future-dated and unset-UTC connections. Existing pinned TLS echo and wrong-pin checks passed. |
| 494 | Partial. P-256 multiplication substitutes a safe scalar for invalid secret inputs and masks rejected outputs after the fixed scalar loop. Native sanitized P-256 field and scalar vectors, invalid scalar and aliasing cases, and existing X25519 vectors passed. Compiler-level timing analysis and full Wycheproof coverage remain open. |
| 495 | Partial. The TLS client negotiates TLS_CHACHA20_POLY1305_SHA256 alongside the existing AES suites and authenticates both handshake and application records. OpenSSL verified encrypted echo and damaged-record rejection, RSA-PSS and X25519 interoperability. HelloRetryRequest and certificate flights above 16 KiB remain open. Existing trust bundle and session-ticket paths are retained. |
| 496 | Partial. SSH supports configurable byte and elapsed-time rekey limits through SSH_REKEY_BYTES and SSH_REKEY_SECONDS. Subsequent fixes check rekey thresholds in `ssh_receive_step()` and compact `p->queued` when `p->queued_read > 0`. Stock OpenSSH host tests passed mid-transfer rekey and interruption. Existing SFTP and persistent host verification are retained at /data/known_hosts. The requested new host-file location, same-connection channel multiplexing and full SCP qualification remain open. |
| 497 | Partial. IPv6 extension order and duplicate destination-header validation are stricter. Fragment tracking has 16 slots, prefers evicting oldest active entries while allowing eviction of oldest rejected entries under saturation, tracks IPv6 atomic-first fragment IDs for collision detection, and increments `counters.dropped[0]` on fragment drops. Native sanitized network tests and QEMU fragment/policy fixtures passed. The existing persisted firewall profile remains available; a fresh default-deny reboot qualification is outstanding. |
| 498 | Partial. VirtIO rejects malformed or oversized receive frames, including unsupported x86 legacy receive offload headers. AArch64 and x86 builds passed. AArch64 PCI VirtIO-net transport and negotiated TSO/checksum offload remain open. |
| 499 | Partial. `drivers/net/virtio_net.c` now pumps `dhcp_renew_service()` across T1/T2 lease renewals without tearing down sockets on unchanged IP/mask, removes the stale `VIRTIO_IFACE` route on `qnet primary off`, and restores router/DNS on `qnet primary on`. Existing multi-uplink recovery passed the QEMU preferred-route, fallback, retained-socket and restored-primary suite. Sanitized WPA group rekey and churn fixtures passed. Physical cable recovery and AP roam/deauthentication stress require hardware verification. |
| 500 | Partial. RP1 Ethernet multicast programming preserves the original saved filter registers across failed retries and restores `HASH_LOW`/`HASH_HIGH` on partial `poll_dma()` updates. Sanitized RP1 and existing IPv6 discovery checks passed. Physical IPv6 and Broadcom multicast parity remain open. |
| 501 | Partial. UPCAP supports TCP/UDP port and interface filters, writes bounded PCAPng output and retains legacy PCAP output. A live QEMU capture produced two expected UDP frames verified by the host parser and reconciled traffic counters. NETSTAT supports -s for existing socket statistics. Driver ring drops and TCP window telemetry remain open. |

## Local verification

- Native DNS, network protocol, certificate, P-256, WPA and RP1 suites with sanitizer coverage.
- OpenSSL TLS 1.3 live and stream tests, including ChaCha20-Poly1305 and wildcard certificates.
- Stock OpenSSH host interoperability and QEMU DNS, uplink and packet capture fixtures.
- AArch64, RV64 and x86_64 target builds, frozen ABI v1.1 check and Python syntax validation.

Generated packet evidence is under `build/tasks492-501/capture/` and uplink evidence under `build/tasks492-501/uplink/`. Hosted GitHub Actions and new physical Pi acceptance are pending.
