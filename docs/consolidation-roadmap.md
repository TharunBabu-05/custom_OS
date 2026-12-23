# Consolidation roadmap

**Status:** proposed  
**Date:** 2026-12-12  
**Scope:** turning OurOS from an impressive, well-evidenced project into a
credible Pi 5 daily driver and a maintainable codebase.

This is not another phase list. The [remaining OS
roadmap](remaining-os-roadmap.md) tracks feature phases; this document tracks
the bottlenecks that make each phase more expensive than it should be. The
guiding rule is: **make the truth legible, then make the core maintainable,
then close the product gaps, then expand generality.**

## North star

> A Pi 5 you can boot, update, and use daily without a serial cable — and a
> codebase a second maintainer can join without reverse-engineering an
> 8,800-line file.

### Definition of OurOS 1.0

- Pi 5 boots from USB, updates A/B, and survives watchdog rollback.
- Wired Ethernet and Wi-Fi both reach DHCP, DNS, and HTTP/TLS, with route
  selection between them.
- USB keyboard, mouse, and storage work through hotplug.
- HDMI desktop is physically verified.
- SD and NVMe writes survive power-cut and remount with matching hashes.
- TLS works with the modern Web; SSH interoperates with stock OpenSSH.
- All archived proof captures are indexed in the [proof matrix](../proofs/README.md).
  CI checks the archive and runs the emulated acceptance suites.
- `process.c` is decomposed; the 142-syscall ABI is frozen and
  conformance-tested.

## Priority table

| Priority | Workstream | Why now | Rough effort | Done when |
|---|---|---|---|---|
| **P0** | Verification truth | Every other claim depends on it; lowest risk, highest leverage | 1–2 weeks | All 192 captures in the matrix; README status generated; CI detects drift |
| **P1** | Kernel decomposition and SMP hardening | Reduces the cost of every future change; closes fatal-only SMP edges | 3–6 weeks | `process.c` split; 142/142 syscalls pass; SMP stress 100 cycles |
| **P2** | Pi 5 hardware closure | The remaining product gaps are specific and testable | 6–12 weeks | HDMI capture; USB hotplug; Ethernet renewal/route selection; SD/NVMe power-cut |
| **P3** | Network/TLS/SSH generality | Makes "networking" true beyond the lab | 8–12 weeks | Modern HTTPS; OpenSSH interop; DNS TCP fallback; IPv6 firewall |
| **P4** | Filesystem and userland scale | Needed only for desktop/server workloads | 12+ weeks | 10k files; 64 handles; third-party app via SDK |
| **P5** | Security review and second maintainer | Long-term risk management | Ongoing | External findings closed; fuzz corpus; contributor builds/tests |

## P0 — Make the evidence legible (1–2 weeks)

The evidence already exists; the system does not consume it. This is the
highest-leverage work in the repository.

1. Fix `scripts/verify-proof.ps1` to default to **all 192 captures**, not only
   `pi5-hardware-acceptance-2026-12-05.txt`.
2. Add per-capture metadata: date, board, commit, scope, PASS/FAIL counts, and
   known anomalies.
3. Regenerate `proofs/README.md` as a 192-row matrix. Add a CI check that fails
   when a capture is unclassified.
4. Generate the README feature table from one source of truth
   (`docs/feature-status.yml`) using maturity levels: **works**, **partial**,
   **probe-only**, **unproven**. Link each row to its proof.
5. Name the roughly 14 orphan test scripts in CI, or move them to
   `tests/manual/` with a README explaining their status.

**Acceptance:** `verify-proof.ps1 -All` reports 192/192; the matrix has 192
rows; README status is generated; CI fails on documentation drift.

## P1 — Decompose the kernel hot core (3–6 weeks)

Freeze new features for this window. The goal is structural, not functional.

1. Create `kernel/syscall/dispatch.c` plus per-family files (`file.c`,
   `process.c`, `vm.c`, `ipc.c`, `net.c`, `security.c`). Move the 142-case
   switch out of `kernel/process/process.c`.
2. Split `process.c` into `lifecycle.c`, `vm.c`, `ipc.c`, `signal.c`, and
   `sched_broker.c`. Keep `process.h` as the contract; do not change the ABI.
3. Add a syscall conformance suite covering every ID, error code, permission
   bit, and filter behavior. `svcfuzz` already exists; make it a gate.
4. Close the SMP fatal edges: "secondary EL0 quiescence unverified" and
   "CPU_ON pending after CPU_OFF". Add a 100-cycle park, resume, restart, and
   stress test.
5. Freeze the ABI with a versioned table and a generated header check.

**Acceptance:** all 142 syscalls pass QEMU and Pi; each new module stays under
roughly 2,000 lines; SMP stress passes 100 cycles; no ABI drift;
`check-doc-sync.ps1` still passes.

The [version 1 syscall table](syscall-abi-v1.tsv) and the backward-compatible
[version 1.1 syscall table](syscall-abi-v1.1.tsv) (which assigns `UOS_ESTOPPED`
unique error code `-30`) define the syscall numbers, published errors and
permission/filter constants.
`python scripts/syscall-abi.py` checks ABI v1 compatibility, unique error codes,
and the generated blocks in `include/user_abi.h`. The kernel's public process
interface remains
`include/process.h`. The exception path enters the dispatcher in
`kernel/syscall/` and the implementations share a private process header.

The QEMU gate runs the syscall sweep, filter checks, permission suite and
the [worker lifecycle stress test](../scripts/test-smp-lifecycle.py).
On Pi 5, `smpstop` parks online workers so `smpstart` can resume them
without another firmware CPU_ON. `smpstop park` exercises the same
resident stop in QEMU. System shutdown retains the PSCI power-off path.

**Complete.** QEMU passed the four 142-ID syscall sweeps and 100 worker lifecycle
cycles, including PSCI power-off and restart. The Pi 5 capture from December 13,
2026 passed the four sweeps, syscall filter inheritance, all three workers
parking and resuming, and the SGI reply checks. Parked page counts, resource
claims, and open-file counts returned to baseline. The Pi run exercised
resident restart. [Pi 5 UART capture](../proofs/pi5-p1-syscall-and-smp-2026-12-13.txt)

To repeat the Pi acceptance, attach the UART with the Pi powered off, run the
harness, then power on the Pi when it starts listening on COM3.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-pi5-hil.ps1 -Port COM3 -P1 -DataFormat v7 -Capture build/pi5-hil/p1.txt
```

The harness checks four 142-ID sweeps, syscall filter inheritance, all three
secondary CPUs parking and resuming, SGI replies, and stable page and resource
claim counts. It can validate the same capture offline with `-Replay`.

## P2 — Close the Pi 5 hardware gaps (6–12 weeks)

Physical direct-cable checks passed for DHCP acquisition, T1 renewal,
T2 rebinding, NAK, expiry, and recovery. The expiry run also verified
carrier stayed up, both socket sessions closed, and a fresh lease
restored off-subnet TCP through the DHCP gateway.
[Pi expiry and recovery evidence](../proofs/pi5-wired-dhcp-expiry-2026-12-13.txt)

1. **Wired Ethernet:** the direct-cable checks and archive replay passed.
   QEMU now verifies IPv4 route preference, failover, and restoration.
   The physical dual-interface run is pending.
   [P2.1 wired acceptance](p2-wired-acceptance.md)
2. **USB:** direct-port keyboard input and disconnect/reconnect passed on
   the Pi. Mouse, hubs, and USB3/UAS retain their existing evidence scopes.
   [Physical keyboard capture](../proofs/pi5-hardware-acceptance-2026-12-05.txt)
3. **SD and NVMe writes:** the marked spare-media commands passed journal
   recovery after QEMU termination on both transports. Physical recovery
   captures are pending.
4. **HDMI:** the 1080p pattern, scroll, UART mirror, and desktop need physical
   display evidence.
5. **RP1 platform:** complete MSI-X live IRQ delivery, test DMA coherency with
   caches enabled, and repeat the GPIO loopback with the series resistor.
6. **Pi Zero 2 W:** the packaged SD image passed kernel, FAT32, and EL0
   checks under QEMU raspi3b. One physical boot remains.
   [Platform acceptance procedures](p2-platform-acceptance.md)

**Acceptance:** renewal/rebinding/NAK/expiry captures; Wi-Fi/Ethernet route
selection; USB keyboard shell input plus hotplug; SD/NVMe write and power-cut
recovery; HDMI 1080p desktop photo or capture; Zero 2 W boot transcript.

## P3 — Network/TLS/SSH generality (8–12 weeks)

Make the networking claims true outside the lab.

1. **TLS:** add RSA, X25519, AES-256-GCM, ALPN, and session resumption.
   Enforce `notBefore`/`notAfter` in pinned-certificate mode. Document the trust
   store story.
2. **SSH:** replace the custom key derivation with RFC 4253, add channels,
   rekeying, and `known_hosts`; test against stock OpenSSH.
3. **DNS:** add TCP fallback on truncation. Decide DNSSEC as an explicit
   non-goal or a later phase.
4. **Firewall:** parse IPv6 extension headers, handle fragmentation, and add a
   default-deny profile.

**Acceptance:** `https://example.com` and a modern RSA/X25519 site; SSH to and
from OpenSSH; a truncated DNS response triggers TCP fallback; firewall
conformance tests.

## P4 — Filesystem and userland scale (12+ weeks)

Only after P2 and P3. This is where "daily driver" becomes "workstation."

1. Dynamic VFS mount table; raise `kfile` beyond 16 handles; raise v7 beyond
   4,096 inodes and 2 MiB writes; add FAT32 fsck or a journal.
2. Userland: dynamic linker or a documented static-only decision; POSIX
   `mmap`; refreshed SDK; package ecosystem.
3. Raise fixed capacities where they bite: allocator, shell history, script
   size, and I/O quanta.

**Acceptance:** 10k files; 64 concurrent handles; power-cut recovery; a
third-party app built with the SDK and installed via `pkgget`.

## P5 — Security and second maintainer (ongoing)

1. External review of the x86 `check_user_code` ordering, TLS pinned-cert time
   handling, SSH key derivation, firewall gaps, and the P-256 side-channel
   disclaimer.
2. Fuzz parsers and syscalls; keep `svcfuzz` and protocol fuzzers in CI.
3. Write architecture decision records and a contributor guide. Get one other
   person to build, test, and capture a proof.

## 90-day sequence

- **Weeks 1–2:** P0. No feature work.
- **Weeks 3–6:** P1. Feature freeze; decomposition and SMP stress.
- **Weeks 7–12:** P2. Wired renewal/route selection, USB shell input and
  hotplug, SD/NVMe writes, HDMI; batch Pi captures.
- **Weeks 13–16:** P3 start. TLS algorithm breadth and SSH RFC compliance.

## What not to do yet

- Do not add syscalls or new subsystems before P1.
- Do not chase GICv3, Bluetooth, or Zero 2 W until the Pi 5 desktop path is
  solid.
- Do not call HDMI done without a physical capture.
- Do not grow the application count; improve application quality and the SDK.
- Do not let the proof corpus stay larger than the proof matrix.

## If you only do three things

1. **Wire all 192 proofs into the matrix.** It makes every other claim honest
   and saves future you from re-reading captures.
2. **Split `process.c`.** It is the single biggest maintainability liability in
   an otherwise well-structured tree.
3. **Make the Pi 5 desktop physically real: HDMI, USB shell input, and
   hotplug.** The wired network path is already ahead of the display path.

## Related documents

- [Remaining OS roadmap](remaining-os-roadmap.md) — phase-oriented feature work.
- [OS status](os-status.md) — subsystem checklist.
- [Proof index](../proofs/README.md) — hardware evidence.
- [Implementation batches](history/implementation-batches.md) — active feature batches.
- [Core VM and SMP](core-vm-smp.md) — kernel and multicore design.
- [OurFS v7](ourfs-v7.md) — storage format and recovery.
