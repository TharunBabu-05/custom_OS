# Batch 6 verification record

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

The local candidate was built from the Batch 6 working tree based on `7a25ac8`. Its packages, SDK and checksums are staged under `build/`. Release promotion requires a committed source revision and a hosted qualification run for that revision.

| Task | Implementation and local evidence | Remaining acceptance |
| --- | --- | --- |
| 512 | RNG200 startup and initial discard use separate deadlines. The sanitized RNG fixture passed, including 584 injected faults, and QEMU verified the first keyring call. | Capture the first keyring invocation on a cold Pi 5 boot. |
| 513 | User-copy preflight checks cover the entire range before modifying the destination. `BADPTR.ELF` passed on AArch64, RV64 and x86-64. Four AArch64 `SVCFUZZ.ELF` instances passed. | RV64 and x86-64 syscall-fuzz coverage remains open. |
| 514 | Windows ASan/UBSan corpus replay and Ubuntu WSL libFuzzer each passed 10,000 cases per target across ELF, TLS, SSH, DNS and firewall parsers. Both sweeps are wired into CI. | Confirm the jobs on a hosted run. |
| 515 | The retirement inventory binds all 191 tracked ZIPs to hashes and proposed GitHub Release URLs. The policy tests passed. | Upload and verify each hosted asset before retiring its Git copy. |
| 516 | The release stage generates `release-sbom.json` and a checksum inventory. The Windows workflow replay, release tests and 16-asset dry run passed. Two isolated builds passed comparison for all four targets. The Pi 5 comparison covers the stable disk regions and excludes the disposable signing fixtures. | Repeat qualification and reproduction against the committed release revision. |
| 517 | Coverage reports capture revision and source drift. Evidence validation classified 199 of 199 captures and the documentation replay passed. | Recapture physical features flagged for review as equipment becomes available. |
| 518 | Five ADRs document ABI evolution, SMP lock order, OurFS v7 commit order, ELF loading and release archives. Documentation link checks passed. | — |
| 519 | The shared build entry point and dev container are in place. Ubuntu WSL passed native fuzz and evidence checks. `build-portable.py --test` built and booted all three QEMU architectures on Windows. | Run the full portable build and QEMU matrix on Linux and macOS. |
| 520 | The contributor guide covers tools, ABI changes, apps, flashing and UART capture. The documentation workflow replay passed in a fresh clone with the batch changes applied. | Complete the second-maintainer tool installation and physical bench walkthrough. |
| 521 | Four release ZIPs and the SDK passed offline verification. AArch64, RV64 and x86-64 passed release acceptance and cross-architecture disk interchange. The Zero 2 W image passed boot-file readback, image hash verification and offline fsck. Extracted SDK, zlib and portable application checks passed on all three QEMU architectures. AArch64 signed deployment and the Pi 5 QEMU signed A/B checks passed. | Collect physical P2 and watchdog acceptance, complete independent replay and qualify the hosted run before tagging. |

The local qualification report in `build/batch6-candidate-summary/release-qualification.json` records `UNQUALIFIED` because the tested candidate came from a modified checkout and hosted job results are missing. After correcting the Windows portable launcher, the refreshed package set in `build/batch6-final-candidate` passed offline verification and its own 14-asset release dry run. The release acceptance and two-root reproduction reports remain bound to the earlier rehearsal artifacts. [Contributor guide](../CONTRIBUTING.md) · [Release procedure](../portable-release.md)
