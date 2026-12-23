# OurOS implementation plan, tasks 46–85

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

**Baseline** · December 13, 2026 · `9f096fe`

This phase starts with P3 networking interoperability, then advances storage,
kernel I/O, userland, and release qualification. It follows
[tasks 26–45](next-20-tasks.md). The current baseline includes Pi 5 syscall and
worker lifecycle acceptance, 16 MiB checked OurFS v7 writes, three-architecture
v7 disk interchange, and a physical Wi-Fi TCP check.

The wired failover run is paused. P2 remains open for physical dual-uplink
failover, SD/NVMe recovery, HDMI desktop, and Zero 2 W boot. Host and QEMU
results below establish their own acceptance scope. The archived P2 results
and remaining physical procedures are in the
[consolidation roadmap](../consolidation-roadmap.md#p2--close-the-pi-5-hardware-gaps-612-weeks).

## Batch 10 · TLS 1.3 interoperability

Extend the existing P-256 and AES-128-GCM path with independently checked
alternatives and certificate rejection cases. Use local reference peers.
[Current TLS evidence](../tls-live.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 46 | Build a reference TLS peer fixture that selects groups, certificate chains, and cipher suites. | CI records the actual negotiated parameters. The existing P-256/AES-128-GCM exchange passes against a stock peer, and a forced unsupported negotiation fails cleanly. |
| 47 | Apply certificate validity and chain constraints consistently in TLS client trust modes. | Controlled UTC tests accept a valid leaf and intermediate, reject expired and future-dated certificates, and cover wrong hostname, unknown issuer, invalid CA constraints, and the documented unset-clock behavior in pinned and CA modes. |
| 48 | Add TLS 1.3 RSA-PSS server authentication and RSA certificate chain verification for the client. | A reference RSA server passes with the expected signature scheme. Wrong issuer, mismatched signature scheme, and invalid signature fixtures fail before application data. The ECDSA path still passes. |
| 49 | Add X25519 key exchange alongside P-256. | Independent vectors pass. A stock peer forced to X25519 completes a verified HTTPS exchange. Invalid peer shares are rejected and a P-256-only peer still works. |
| 50 | Add TLS_AES_256_GCM_SHA384 with the corresponding transcript and key schedule. | Host hash, key schedule and record vectors pass. QEMU exchanges data with a reference peer forced to AES-256-GCM and rejects a failed record authentication. AES-128-GCM still works. |

Do 46 first. Use the fixture for 47–50 and record actual negotiations in each test.

### Batch verification

| ID | Verified scope |
| --- | --- |
| 46 | The host fixture recorded the suite, key exchange and signature scheme. A reference OpenSSL peer exchanged application data in both directions with the original profile and refused an unsupported suite. |
| 47 | Host checks rejected wrong DNS names, unknown issuers, invalid intermediate constraints, expired or future-dated chains, and unset UTC. The pinned transcript fixture checked its validity boundaries through the trust policy. |
| 48 | OpenSSL signatures passed RSA-PSS and PKCS#1 SHA-256 verification. Wrong schemes and altered signatures failed. AArch64 QEMU fetched HTTPS through an RSA chain with RSA-PSS CertificateVerify. |
| 49 | X25519 vectors checked shared-secret agreement, input encoding, and zero-secret rejection. QEMU negotiated X25519 with a forced peer and retained P-256 interoperability. |
| 50 | SHA-384, the TLS HKDF schedule, and AES-256-GCM vectors passed. QEMU fetched HTTPS with the forced AES-256 suite, and a deliberately damaged application record failed authentication in the host fixture. |

The host fixture also passed under Clang ASan and UBSan. RV64 QEMU passed
its HTTPS and hostname-rejection regression. Pi hardware verification
remains pending for this batch.
[TLS profile and test links](../tls-live.md#reference-peer-interoperability)

[Pi 5 A/B ZIP](../../image_files/OurOS-Pi5-header-tls13.zip) ·
[AArch64 QEMU ZIP](../../image_files/OurOS-QEMU-AArch64-tls13.zip) ·
[RV64 QEMU ZIP](../../image_files/OurOS-QEMU-RV64-tls13.zip)

## Batch 11 · HTTPS and trust lifecycle

Build on the TLS fixture and the existing HTTP and package clients.
[HTTPS package workflow](../package-download.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 51 | Add a persistent, versioned root trust bundle with explicit administrator-controlled updates. | The same verified bundle loads after reboot. Corrupt or interrupted replacements leave the previous bundle usable, and untrusted sites fail. Existing explicit pin configurations retain their documented behavior. |
| 52 | Add ALPN negotiation and enforce the selected protocol at HTTP client and server entry points. | A stock peer negotiates HTTP/1.1 in both directions. A peer offering only an unsupported protocol fails cleanly. The agreed compatibility path with no ALPN is covered. |
| 53 | Add bounded TLS 1.3 ticket-based resumption with no early data. | A stock peer observes a full handshake followed by genuine resumption. Expired tickets and changed hostname, trust configuration, or ALPN cannot reuse the cached session. |
| 54 | Tighten HTTP streaming, timeouts and connection reuse across `HTTPGET.ELF` and the package downloader. | QEMU downloads a multi-megabyte body with bounded memory, exercises chunked and fixed-length responses over a reused connection, and rejects truncated or conflicting framing without publishing a partial artifact. |
| 55 | Add same-origin and cross-origin HTTPS redirect handling to the shared HTTP client path. | A local two-origin fixture checks redirect limits, certificate validation on every HTTPS hop, downgrade rejection, and removal of origin-scoped credentials when the origin changes. |

Do 47 before 51, 52 before 53, and 54 before 55. The reference service and its
test certificates run locally in CI.

### Implementation and verification

- The monitor installs a versioned, SHA-256-checked CA bundle on AArch64.
  `httpget ... system` reopens it after reboot. The acceptance fixture
  checks corrupt and interrupted replacements on a disposable v5 volume.
- HTTP/1.1 ALPN works with a stock OpenSSL peer in both directions. The
  fixture checks unsupported protocol lists and omitted ALPN.
- OpenSSL observed full authentication followed by ticket resumption on
  a new QEMU connection. Host tests check ticket expiry and binding to
  the requested hostname, port and trust configuration.
- The AArch64 QEMU fixture streamed 2 MiB of fixed-length content and
  64 KiB of chunked content over the same HTTPS connection. The package
  client shares the framing parser and verifies the complete response
  before publishing.
- The fixture exercised same-origin and configured cross-origin HTTPS,
  as well as the redirect limit, downgrade rejection, and rejection of
  a hostname that lacks an explicit address mapping.

[HTTPS commands and scope](../tls-live.md#persistent-trust-and-http) ·
[Pi 5 A/B ZIP](../../image_files/OurOS-Pi5-header-https.zip) ·
[AArch64 QEMU ZIP](../../image_files/OurOS-QEMU-AArch64-https.zip) ·
[RV64 QEMU ZIP](../../image_files/OurOS-QEMU-RV64-https.zip)

## Batch 12 · OpenSSH interoperability

Advance the existing SSH app and PTY path with a stock OpenSSH endpoint in
each direction. Keep credentials and test keys confined to disposable fixtures.
[Current network applications](../distributed-networking.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 56 | Align the SSH transport handshake, exchange hash, and key derivation with SSH-2 for a documented common algorithm set. | OurOS and stock OpenSSH negotiate and complete the transport in both directions. Unsupported negotiations and failed host signatures close the connection cleanly. |
| 57 | Add persistent SSH host trust with explicit verification and `known_hosts` storage. | A provisioned host key connects after reboot, an unknown host follows the configured policy, and a changed key is rejected. A failed trust-store write leaves the prior record intact. |
| 58 | Add interoperable public-key user authentication linked to OurOS credentials for inbound sessions. | Stock OpenSSH authenticates with an authorized key. Unknown or removed keys fail, and the successful session starts with the configured UID, GID, and capabilities. |
| 59 | Complete scoped SSH session channels for command execution and interactive PTYs. | Stock client and server tests check nonzero exit status, stdin EOF, window resizing, channel flow control under backpressure, and independent cleanup of two simultaneous sessions. |
| 60 | Add SSH rekeying during active sessions. | Low fixture thresholds trigger rekey in both directions during a checksummed transfer. Existing channels remain usable, and a failed rekey leaves no sessions, PTYs, or file handles behind. |

Do 56 before 57–59. Exercise 60 over the authenticated sessions from 58–59.

Local verification covered both directions with stock OpenSSH. The AArch64
QEMU guest accepted an authorized account, ran overlapping command and PTY
sessions, handled live window resize and stdin EOF, rejected a removed key,
and transferred 96 KiB with low rekey limits. After an injected write failure
and reboot, the SSH client connected using the prior `known_hosts` entry.
The host fixture also forced rekeys from each side and interrupted a rekey.
[SSH test harness](../../scripts/test-ssh-interop.py)

## Batch 13 · DNS, IPv6 and packet policy

Extend the existing dual-stack QEMU networking path using local DNS servers
and packet fixtures. The Pi Ethernet and Wi-Fi route test can stay paused.
[Current network acceptance](../p2-wired-acceptance.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 61 | Retry truncated DNS UDP replies over TCP in the resolver. | A local server sets TC on UDP and returns the answer over TCP. Fragmented TCP reads, mismatched reply IDs, invalid lengths, deadlines, and socket cleanup are tested. |
| 62 | Add end-to-end AAAA resolution and dual-stack connection selection to the client runtime. | QEMU resolves and reaches an IPv6-only local HTTPS peer, reaches an IPv4-only peer, and falls back within a bounded deadline when a dual-stack peer has one unreachable address. |
| 63 | Share a bounded IPv6 extension-header parser between transport dispatch and firewall classification. | Both paths agree on the transport header for supported chains. Invalid lengths and unsupported chains take the same documented disposition, and required NDP and SLAAC traffic continues to work. |
| 64 | Add bounded IPv4 and IPv6 fragment reassembly for local delivery with a consistent firewall decision on completed datagrams. | Valid out-of-order datagrams reassemble under the configured limits. Overlaps, expiry, and table exhaustion are handled deterministically. Fragment processing cannot bypass the port policy, and queue allocations return to baseline. |
| 65 | Add an opt-in default-deny profile with named interface and service rules. | QEMU tests DHCP, NDP, DNS, reply traffic, explicitly enabled services, and denied unsolicited connections. Policy changes have counters and recover cleanly after rejected updates. |

Do 61 before 62 and 63 before 64–65. Exercise both IP families in the final
policy suite.

The AArch64 QEMU gate covers DNS UDP truncation, partial TCP reads, wrong
transaction IDs, invalid frame lengths, timeouts, and successful retry. The
HTTPS fixture serves IPv4-only and IPv6-only endpoints and a dual-stack name
with an unreachable IPv6 address. The firewall profile is active during IPv4
DHCP, IPv6 SLAAC, DNS, and HTTPS. A second fixture injects valid out-of-order
IPv4 and IPv6 fragments and checks delivery and filtering on the completed
packet. Host tests cover overlap, expiration, queue exhaustion, and TCP reset
cleanup. [QEMU network fixtures](../../scripts/test-tls13-qemu.py) ·
[Host protocol checks](../../tests/net_protocols_host.c)

[Pi 5 A/B acceptance ZIP](../../image_files/OurOS-Pi5-header-dns-policy.zip) ·
[AArch64 QEMU ZIP](../../image_files/OurOS-QEMU-AArch64-dns-policy.zip)

## Batch 14 · OurFS v7 capacity and recovery

Build on the existing 16 MiB write path, journal replay, and checked disk
interchange. Use disposable sparse images and retain prior-format fixtures.
[Current on-disk format and test scope](../ourfs-v7.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 66 | Raise v7 inode capacity with a versioned, dynamically allocated inode index. | A checked image creates and reopens at least 10,000 entries, reclaims unused inode blocks, and passes offline reachability and bitmap checks after interrupted growth. Older volumes still mount, and older readers reject the new format feature. |
| 67 | Add a persistent directory name index for large directories. | Lookup, duplicate detection, readdir, and cross-directory rename pass on a 10,000-entry directory. Replay and fsck agree with the inode records, and the benchmark records the lookup cost before and after indexing. |
| 68 | Support streamed files of at least 128 MiB with bounded metadata transactions and memory. | A scratch volume accepts sequential and sparse creation, positioned patches, truncate and regrowth. Host hashes match after reboot, and injected cuts preserve committed journal boundaries under the documented durability contract. |
| 69 | Add resumable deletion and allocation reclamation for large snapshot trees. | A multi-transaction snapshot is removed from the namespace atomically. Cuts during reclamation resume safely, free only unreachable blocks, and leave live reflinks readable with matching hashes. |
| 70 | Add a read-only FAT32 consistency checker for `/exchange` images. | Independent fixtures detect inconsistent FAT mirrors, cross-linked or cyclic chains, and invalid directory records. Healthy exchange images pass, and running the checker leaves every input image hash unchanged. |

The host test created and reopened a 10,000-entry directory. An indexed
lookup used 37 sector reads against 2,680 in the legacy scan benchmark.
The same suite covers 128 MiB files and cut points during inode growth,
positioned writes, and snapshot removal. The FAT32 checker passes factory
exchange images and detects corrupt mirrors, cycles, cross-links, and
invalid directory records without modifying the input files.
[Indexed format and recovery](../ourfs-v7.md) ·
[FAT32 checker tests](../../scripts/test-fsck-exchange.py)

[Pi 5 A/B acceptance ZIP](../../image_files/OurOS-Pi5-header-v7-capacity.zip) ·
[AArch64 QEMU ZIP](../../image_files/OurOS-QEMU-AArch64-v7-capacity.zip)

Do 66 before 67. Start 69 with the existing snapshot fixtures, then repeat the
recovery run on the larger volumes from 66–68.

## Batch 15 · VFS and multicore I/O

Extend the existing worker file and VirtIO completion paths in measured
increments. Keep the existing public syscall IDs and verify their contracts.
[Current SMP and VM paths](../core-vm-smp.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 71 | Replace fixed VFS mount dispatch with a reference-counted mount registry. | Multiple test volumes appear correctly in `/proc/mounts`. Concurrent lookup and unmount handle busy references, nested paths, and namespace isolation. Existing `/boot`, `/data`, and `/exchange` fixtures still pass. |
| 72 | Raise the AArch64 regular-file handle capacity from 16 to at least 64 open handles using a growable table. | Fork, exec, close, cursor sharing, and file locks work at capacity. Stale handles fail after slot reuse, quota exhaustion returns the expected error, and resources return to baseline. |
| 73 | Make blocked file and ring I/O operations safe across descriptor close, cancellation, and reuse. | Deterministic host schedules and QEMU cover the submit/close/timeout races. Each request completes once, stale requests never target a recycled descriptor, and pinned pages are released. |
| 74 | Execute independent checked-v7 reads and metadata lookups from AArch64 workers with explicit inode and mount lifetimes. | Four-CPU QEMU shows concurrent work on separate workers while a different process renames or unlinks files. Open readers see the expected inode, lock-order checks pass, and teardown restores counts. |
| 75 | Add bounded dirty-page writeback and backpressure for the v7 shared page cache. | Four-CPU QEMU mixes buffered I/O and shared mappings under a small cache budget. Dirty data respects the configured budget, acknowledged `fsync` and `msync` survive replay, and errors reach the caller. |

Do 71–73 before 74. Use 74 and the existing crash-workload fixture to qualify 75.

Batch results on AArch64

- The mount inventory, nested auxiliary lookup, and busy-unmount behavior are
  covered by the owned-file host suite. The namespace QEMU fixtures cover
  rooted pathname resolution and the existing virtual files.
- The same host suite opens 64 handles, clones them to 128, checks exhaustion
  before a file is changed, and releases all handles. QEMU fork and mapping
  regressions also exercise exhaustion above the old limit.
- The thread QEMU suite replaces a numbered descriptor while a ring read is
  blocked. It checks the submitted tag, the replacement pipe's contents,
  timeout completion, and process resource counts.
- Four-CPU QEMU recorded worker-local positioned reads from a checked
  resident v7 window. Cold reads and pathname metadata still go through
  the boot CPU. Open v7 descriptions retain the
  path lease, so independent inode lifetime across rename or unlink remains
  open.
- The v7 workload crosses the 32-page dirty limit and checks a full-file hash
  after stopping QEMU. The scale suite verifies persistence after `fsync`
  and `msync`, including the prior bytes after injected write errors.

## Batch 16 · SDK, packages and application delivery

Use the existing runtime, signed package format, and service supervisor to
prove a third-party application can be built, installed, started, and updated.
[Package and storage applications](../storage-apps.md)

| ID | Task | Acceptance |
| --- | --- | --- |
| 76 | Publish a versioned host SDK sysroot with headers, runtime libraries, linker settings, and cross-toolchain examples. | A clean workspace builds the same sample for AArch64, RV64 and x86_64 from the SDK alone. Resulting binaries boot or run in their corresponding QEMU guests. |
| 77 | Add a targeted POSIX behavior suite for the documented SDK surface and close the gaps exposed by the chosen port. | Tests cover stdio buffering, path and descriptor errors, file locking, synchronization, and the explicitly supported mapping modes. Architecture-specific limits appear in the results. |
| 78 | Build and package a small upstream C application against that SDK. | A pinned upstream release with a recorded license builds from source, runs its applicable upstream tests in QEMU, and reads or writes a file retained on `/data` after reboot. |
| 79 | Make application upgrades recover as a complete transaction across payload and package database updates. | A QEMU interruption at each publication boundary preserves the previous launchable version or the verified replacement together with matching package metadata. A failed update preserves user configuration. |
| 80 | Add a repeatable signed-package-to-service deployment check. | A fresh guest verifies and installs the signed package, starts a service with preconfigured credentials and resource limits, exercises restart and health checks, then stops and removes it with no handle or service leaks. |

Start 76 before 78, using 77 to guide the port. Task 80 exercises the package
lifecycle from 78–79.

Batch verification

- The same sample ran on all three QEMU targets after compilation from an
  extracted host SDK. AArch64 also passed the POSIX buffering, errno,
  record-lock, sync, and mapping tests.
- Upstream inih r62 matched its full default file-test baseline. The signed
  CLI read the same configuration before and after reboot.
- Cuts after staging payloads, syncing the replacement index, and publishing
  it recovered the expected executable and metadata on v7. A signed v5
  upgrade also reopened successfully.
- The signed service passed its health check under a nonroot identity and
  enforced a page budget. Restart retained its settings, removal while
  configured was refused, and stop, forget, and remove restored the service
  page and file-handle baselines.

## Batch 17 · Cross-architecture reliability and release

Use the independent architecture jobs and existing release manifests as the
entry point for qualified candidate ZIPs.
[Current verification workflow](../../.github/workflows/verify.yml)

| ID | Task | Acceptance |
| --- | --- | --- |
| 81 | Extend the shared acceptance suite with descriptor readiness, shared-mapping durability, and staged install cases where supported. | AArch64, RV64, and x86_64 report each test separately. An advertised capability regression fails its job, and a declared unsupported capability is visible in the matrix. |
| 82 | Add a CI check that each shipped native ELF and shared library matches its ZIP architecture and SDK version. | A mixed-architecture app tree, mismatched library ABI, and omitted required runtime are detected from extracted ZIP contents. Each valid candidate passes. |
| 83 | Gate new protocol and filesystem parsers with deterministic adversarial input and sanitizer regressions. | Host CI replays the fixed corpus for TLS, SSH, DNS, IPv6, v7, and FAT32. A failure reports the fixture or seed, and fixed defects remain covered by small reproducible regression cases. |
| 84 | Add comparable per-target I/O and latency baselines with a reproducible QEMU workload. | CI emits JSON for v7 positioned-write cost, TLS handshake time, I/O throughput, and scheduler delay with revision, QEMU version, workload size and CPU count. Deterministic counters catch regressions, and runtime samples report their variation. |
| 85 | Qualify an upgrade from the prior shipped ZIP to the new verified release. | Extracted QEMU releases boot and the upgrade reopens the prior `/data` sentinel, ownership and hashes. The Pi 5 A/B candidate passes the emulated signed upgrade and fallback checks and ships with a manifest. Physical boot or fallback is recorded only when captured. |

Add each regression to its feature batch, then integrate the results in 81–84.
Task 85 follows the candidate acceptance run.

Release verification produces one result per target. The AArch64 checks
exercise mixed descriptor readiness, mapped-data durability after abrupt
QEMU shutdown, and a signed install interrupted before index publication.
RV64 checks numbered TCP readiness. x86_64 checks socket-event readiness.
Shared writable mappings and staged package installation are recorded as
unsupported on RV64 and x86_64.

The release manifest inventories boot FAT executables and libraries on
each slot, checks their ELF architecture and calling-convention flags,
and checks the declared SDK version and required runtime files. Schema
one manifests are still readable for the prior-release migration test.
New release acceptance requires schema two.

Each QEMU candidate emits three samples for storage and child dispatch
round trips with checked operation and byte counts. RV64 and x86_64
sample whole-file replacement where positioned writes are unavailable.
AArch64 and RV64 measure TLS handshakes at a loopback reference peer. The
x86_64 result records its missing HTTPS client. Timing variation is
reported independently of the deterministic workload checks.

The benchmark and upgrade checks operate on extracted or copied regular
images. Upgrade swaps the boot partition and kernel while retaining the
prior disk's data partition and validates its file contents and ownership
again. Physical Pi 5 results remain independent of the emulated signed
A/B checks.


## Delivery rules

Work in batches of five. Mark a task verified only when its acceptance check
passes. Record the source revision, the target, and the log or proof path.
Use the existing documentation/evidence and syscall ABI checks at each batch
boundary. Link individual results from the feature status source when they
change the documented maturity.

For each completed implementation batch, build and independently verify the
ZIP and manifest for each affected OS target. Keep the verified ZIP and remove
temporary raw images after validation if they are unnecessary for flashing.
Provide a commit message without task numbers. The repository owner pushes
the changes.

Start with task 46. It gives tasks 47–60 a repeatable interoperability check
without needing a Pi network connection.

The next implementation phase is [tasks 86–125](next-40-tasks-86-125.md).
