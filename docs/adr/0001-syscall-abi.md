# 0001 Preserve the syscall ABI

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

OurOS ships compiled applications, shared libraries and SDK archives across AArch64, RISC-V 64 and x86-64. Breaking syscall numbers, struct layouts or negative errno constants silently corrupts existing binaries and invalidates previously issued release manifests.

## Decision

Freeze the historical v1 syscall and errno table (`include/user_abi.h`, checked by `scripts/syscall-abi.py`) and record compatible extensions under ABI v1.1 (`OUROS_SYSCALL_ABI_MINOR=1`, `include/sdk_version.h`). Allocate new syscall IDs strictly at the end of `enum uos_syscall` with one explicit ID per slot starting at zero. Assign `UOS_ESTOPPED` its own unique errno value under v1.1 rather than colliding with an existing errno.

Runtime capability discovery uses `UOS_SYS_SYSTEM_STATS` with `UOS_STATS_ABI_CAPS` (`include/sdk_caps.h`, `sdk_abi_report()`, `uos_abi_query()`), falling back to `/proc/abi` and compiled defaults. Package `compat.txt` checks accept `abi_minor=0` for v1 baseline packages and reject future minor requirements.

## Alternatives considered

- **Renumbering existing syscalls or reusing errno slots:** rejected because shipped EL0 binaries and SDK samples would misinterpret error conditions.
- **Bumping the major ABI version for additive changes:** rejected because existing v1 binaries remain binary-compatible on v1.1 kernels.

## Consequences

- `python scripts/syscall-abi.py` and `scripts/check-doc-sync.ps1` fail CI if any frozen v1/v1.1 ID or errno changes or drifts from documentation.
- Unsupported operations on a given architecture must return the documented negative error (`UOS_ERROR` / `UOS_ENOSYS` / `UOS_EACCES`).
- Any breaking contract change requires a new major ABI generation and an explicit replacement ADR.
