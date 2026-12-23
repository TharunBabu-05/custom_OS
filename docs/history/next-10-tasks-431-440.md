# Tasks 431-440 - Shell, filesystem tools and runtime robustness

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

The [371-430 implementation roadmap](next-60-tasks-371-430.md) completed the
preceding portability, desktop and security phases. This batch extends the
existing command-line tools and their shared runtime.

| ID | Implementation | Acceptance |
| --- | --- | --- |
| 431 | Make argument expansion failure atomic. | Clear the packed arguments and wildcard mask on failure; reject incomplete lookup values and invalid numeric parser pointers. |
| 432 | Validate stored process environment entries. | Reject malformed names and values before reads or mutations; preserve the existing fixed-capacity environment ABI. |
| 433 | Make recursive directory traversal preserve the input path. | A traversal may enumerate exactly 1024 entries in one directory, rejects a 1025th entry, and preserves the original path on success or failure. |
| 434 | Add file-type selection to find. | Support `find PATH -type f` and `-type d`, including combination with `-name`; reject invalid types. |
| 435 | Add selective word-count output. | Support `wc -l`, `-w`, `-c` and combined flags; keep the default line, word and byte counts. |
| 436 | Add delimited-only field selection. | `cut -s` suppresses input records without the requested delimiter, while regular cut keeps them. |
| 437 | Add unique sorting. | `sort -u` collapses identical sorted records; it works with reverse sorting. |
| 438 | Add duplicate and unique run selection. | `uniq -d` emits repeated adjacent records once; `uniq -u` emits singletons. Both work with count output. |
| 439 | Complete short writes in shared text output. | Advance by the actual positive write count; stop on zero or error without repeating written bytes. |
| 440 | Extend ustar member interoperability. | Accept spaces in archive member names while retaining traversal, component and archive-size validation; reject null API inputs. |

The ustar format remains bounded to 32 KiB and 62 members. File creation
continues to follow the destination filesystem's naming rules.

## Verification commands

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-app-args.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-app-env.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-user-tools.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-ustar.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-apps.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-native-tools.py --image <current-native-fixture>
```

The new host suite runs through `test-host.ps1`; the native QEMU application
suite invokes the new command regression before the existing application tests.

## Local verification

- GCC and Clang ASan/UBSan passed the four targeted host suites, including
  20,000 argument mutations, 20,000 environment model operations, archive
  validation, directory limits and simulated short writes. The sanitized
  profile suite passed 15,000 mutations and the security corpus passed
  4,800 parser mutations.
- All 169 AArch64 applications, the AArch64 QEMU kernel and the Pi 5
  header-UART kernel built. A QEMU guest using the rebuilt shell
  and tools passed the command regression including file searching, counting,
  sorting, field selection and tar comparison. It exited with 23 children
  reaped and zero open file handles.
- All 55 Python regression tests, documentation synchronization, the frozen
  syscall ABI and the 199-capture evidence index passed.
- Physical Pi 5 testing and hosted GitHub Actions remain pending.
