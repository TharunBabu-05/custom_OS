# Portable release qualification

The [release policy](../boards/release-policy.json) defines reference QEMU
channels and the Pi 5 preview channel. The maintenance roles identify areas
of responsibility, with the repository issue tracker as the shared contact.
Named maintainers and physical firmware baselines await qualification.

Support begins on the date a candidate passes the portable release gate
and lasts 90 days. During that window maintainers review reported regressions
against the published firmware and artifact hashes. Preserve the previous
verified image and backup until an upgrade succeeds. For Pi 5, follow the
[A/B recovery procedure](pi5-release-handoff.md). For QEMU restore the
previous kernel and boot volume with its matching backup.

To retire a profile, record the reason, final qualified revision, support
end date and migration instructions in the compatibility catalog and issue
tracker. Keep previous artifacts and evidence available throughout the
published support window. A firmware or driver change requires fresh
qualification for the affected profile.

## Migration

The release interchange suite now backs up and restores a populated OurFS
volume before moving from AArch64 to RV64 to x86_64 and back. The restored
volume moves to a different LBA on each transition, preserving ownership,
mode, file contents and a settings file. The SDK contract uses the same
backup migration before installing and reopening the signed executable
for the destination architecture.

## Artifact inventory and independent replay

Stage the candidate with `scripts/publish-release.py stage RELEASE SUMMARY
--output STAGING`. The staged `release-sbom.json` binds the source and ABI,
target toolchains, firmware pins and artifact hashes. `SHA256SUMS.txt` also
covers the BOM. Use a fresh directory for a second staging run or a
`publish --dry-run` rehearsal. Publication checks the staged hashes and
requires the named tag to exist before creating a GitHub Release.

The [retirement manifest](../boards/archive-retirement.json) records the
checksums of legacy Git ZIPs and their intended release URLs. A `retained`
record still resolves through Git. Mark an asset `retired` after copying it
to the recorded URL and independently verifying its SHA-256. Remove that
ZIP and its allowlist entry together, preserve the sidecar, and run
`python scripts/check-repo-bloat.py --verify-remote`. Earlier commits retain
the original binaries.

Use a release directory containing the four ZIPs and their sidecars, plus
the corresponding SDK. The inventory binds source inputs, build provenance,
toolchains, native boot dependencies, profile hashes, and artifact hashes.

```powershell
python scripts/portable-release.py inventory build/release-download --sdk build/release-download/release-target-aarch64/sdk/OurOS-SDK-v1.zip --output build/producer.json
```

On an independent machine verify the downloaded release set with the same
script, using `replay` and `--candidate build/producer.json`. Keep the resulting
report as `build/replay.json`. Use the actual SDK path on each machine.

## Extended physical workloads

Prepare each checklist using `prepare`, the same directory and SDK arguments,
`--workload pc-desktop --target x86_64` (or `arm-rv-server` with aarch64 or
riscv64, or `pi5-daily` with pi5), and a new output JSON path. Record the
operator, exact board and firmware, timezone-aware start and finish times,
and the evidence for each check. Each workload requires at least two hours,
with reboot recovery. Evidence entries contain a relative file path and its
SHA-256. The operator must attest that the captures came from the stated
physical candidate. Keep credentials out of captures. Use the
[Pi 5 daily-use procedure](pi5-release-handoff.md) as applicable.

## Publication gate

First run the existing `promote-release.py --preview` procedure on the
candidate using hosted CI, physical installation, update, rollback, daily
use and replay evidence. Then run `portable-release.py gate` with the same
release directory and SDK, `--promotion` pointing to its promotion JSON,
`--producer` containing the producer host ID, `--replay` pointing to the
independent inventory, and one `--observations` argument per physical
workload. A blocked verdict exits nonzero and records outstanding gates.

A qualified verdict supplies the support dates for the release announcement.
Publish the matching installers, SDK, checksums, known gaps, policy and
qualification evidence together via GitHub Releases (`scripts/publish-release.py`;
new `.zip` and `.img` binaries are excluded from Git tracking). Publication
requires an authorized release operator. No physical workload or independent
host is available in the current development session.
