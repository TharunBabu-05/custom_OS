# 0005 Publish binary archives through releases

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

Tracking multi-megabyte `.img` and `.zip` build artifacts in Git bloats clone sizes, slows CI and obscures code diffs. Historically tracked release ZIPs remain in Git history and cannot be dropped until their hosted replacements are checksum-verified.

## Decision

Store source code, manifests (`*.manifest.json`), checksums and text evidence in Git, and ignore all new `.zip` and `.img` files via `.gitignore`. Enforce this invariant with `scripts/check-repo-bloat.py`, which checks tracked files against the legacy allowlist and scans working-tree additions using NUL-delimited `git status --porcelain -uall -z` so unignored archives inside untracked directories or paths with spaces/quotes cannot bypass detection.

Stage release archives, SDK ZIPs, `release-sbom.json` and `SHA256SUMS.txt` outside the repository through `scripts/publish-release.py` and verify the four-target artifact set with `scripts/verify-release-set.py`, `scripts/release-candidate.py` (recording both `syscall_abi` and `syscall_abi_minor`) and `scripts/release-qualification.py` (emitting a consistent JSON schema for both qualified and `UNQUALIFIED` verdicts).

Retire legacy tracked ZIPs recorded in `boards/archive-retirement.json` only after uploading and independently verifying their SHA-256 bytes at tagged GitHub Release URLs, removing each retired ZIP from both the active tree and allowlist in the same commit without rewriting Git history.

## Alternatives considered

- **Rewriting Git history with `git filter-repo`:** rejected because it breaks existing commit hashes referenced by signed manifests, proofs and external clones.
- **Git LFS:** rejected in favor of immutable, checksum-bound GitHub Release assets verifiable with standard HTTP and `SHA256SUMS.txt`.

## Update, 2026-12-23

The 191 legacy ZIPs stay tracked. They are the images that matched the
hardware captures, they hold about 466 MB, and the repository is well under
GitHub's 1 GB guideline. Retiring them would shrink only new checkouts,
because history keeps them, and the repository has no forks to coordinate
with. The allowlist still freezes the set, so no archive can be
added. The `--retire` tooling stays available if the size ever matters.

## Consequences

- `tests/repo_bloat_test.py` guards tracked files, `.gitignore` rules, NUL-delimited status scanning and retirement verification.
- Release promotion remains `BLOCKED` until exact-revision hosted CI, reproducibility checks and physical Pi 5 acceptance complete.
