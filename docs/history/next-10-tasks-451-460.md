# Tasks 451-460 - Kernel stability, ABI v1.1, portability and regression hardening

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

This batch resolves the ABI v1 error collision with backward-compatible ABI v1.1,
fixes namespace/thread/exec resource-management bugs, aligns RV64 and x86-64
numbered-descriptor parity, hardens kernel file and OurFS v7 error paths, and
pairs these changes with CI repository-bloat controls and GitHub Releases distribution.

| ID | Implementation | Acceptance |
| --- | --- | --- |
| 451 | Syscall ABI v1.1 and unique `UOS_ESTOPPED`. | Publish [syscall-abi-v1.1.tsv](../syscall-abi-v1.1.tsv) assigning `UOS_ESTOPPED = -30`, keep v1 major `1` and non-colliding values intact, enforce error uniqueness and v1 compatibility in `scripts/syscall-abi.py`, expose `OUROS_SYSCALL_ABI_MINOR` / `abi_v1_1`, and map `UOS_ESTOPPED` distinctly to `ECANCELED`. |
| 452 | Namespace-aware `UOS_SYS_VM_REVOKE`. | Resolve peer task by unique `owner` via `proc_task(region->peer, true)` instead of global PID lookup, and verify shared region revocation inside `UOS_CLONE_NEWPID` namespaces (`NSCHK.ELF`). |
| 453 | Thread credential, policy and `io_ring` inheritance. | Inherit `uid`, `gid`, `permissions`, `file_mask`, `syscall_filter` and `cwd` into worker threads, and route poll refresh, descriptor transfers, `sendfile` and `io_uring` checks through `proc_address_space(p)`. |
| 454 | `execve` staging and teardown leak fixes. | Validate execute mode with `fs_mode_allows(&mode, 0100)`, stage `uid`/`gid`/`permissions`/`file_mask` before image load, preserve `fd_generation`, release thread page charge even on unmap error, and free `poll_items` in `proc_poll_close`. |
| 455 | Kernel teardown & pin refcount audit. | Preserve mapping pin and charge invariants across thread teardown and cloned owners under host ASan/UBSan and QEMU `-Governance` / `-ProcessPolicy` / `-Threads` / `-UnifiedPoll`. |
| 456 | POSIX portability & errno edge-case hardening. | Check negative FDs in `dup2`/`dup3`/`lseek`/`close`/`fsync`/`bind`/`connect`/`listen`, guard `mmap` size overflow, and report `ENOENT` for empty `opendir("")` paths. |
| 457 | RV64 & x86-64 numbered-descriptor & exec parity. | Support `UOS_NFD_FSTAT` cleanly in RV64 and x86-64 `UOS_SYS_NUMBERED_FD` dispatch and close `UOS_CLOEXEC` file handles on x86-64 `replace_process` (`exec`). |
| 458 | `kfile` pin & clone integrity hardening. | Keep `file->mappings` balanced in `kfile_clone_owner` and reject mapping-pin tokens in `kfile_truncate`, `kfile_dup_to`, `kfile_set_cloexec` and `kfile_set_append`. |
| 459 | OurFS v7 chained-extent scrub reporting. | Report non-zero `failed_block` across secondary chained extent sectors during `read_file_inode` / `ourfs_v7_scrub_step`. |
| 460 | Expanded regression coverage (Task 461 alongside). | Expand unit, ASan/UBSan host (`kfile_host`, `ourfs_v7_host`), `posixchk`, `nschk`, `sdk_contract`, `repo_bloat_test`, `syscall_abi_test` and `release_publish_test` gates; stop tracking new `.zip`/`.img` files in Git while distributing releases via GitHub Releases (`scripts/publish-release.py`). |

## Verification

- `python scripts/syscall-abi.py` and `python -m unittest tests/syscall_abi_test.py tests/repo_bloat_test.py tests/release_publish_test.py`
- `python scripts/check-repo-bloat.py` and `powershell -NoProfile -ExecutionPolicy Bypass -File scripts/check-doc-sync.ps1`
- Host GCC and Clang ASan/UBSan suites (`test-process-state.ps1`, `test-files.ps1`, `test-ourfs-v7`, `test-tasks.ps1`, `test-resources.ps1`, `test-user-mmu.ps1`)
- Cross-target builds (`build-apps.ps1`, `build.ps1`, `build-riscv64.ps1`, `build-x86_64.ps1`) and QEMU validation (`test-shell-qemu.ps1 -ProcessPolicy -Governance -PosixRuntime -Threads -UnifiedPoll` + RV64/x86-64 smoke checks)
