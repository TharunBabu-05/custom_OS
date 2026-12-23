# Tasks 441-450 - POSIX runtime compatibility

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

This batch extends the SDK's existing partial POSIX runtime using the native
numbered descriptor, working-directory, process and timing interfaces.

| ID | Implementation | Acceptance |
| --- | --- | --- |
| 441 | Caller-buffer `getcwd`. | Return the current directory, accept large buffers, and report insufficient capacity without modifying the destination. |
| 442 | `pipe2` with close-on-exec. | Support zero flags and `O_CLOEXEC`, reject other flags, and share the implementation with `pipe`. |
| 443 | `dup3` with close-on-exec. | Duplicate into a specified descriptor, preserve stream position and reject identical descriptors or unsupported flags. |
| 444 | Second-based `sleep`. | Return the rounded unslept interval when interrupted. |
| 445 | Microsecond-based `usleep`. | Convert the interval safely to `nanosleep` and propagate interruption or failure. |
| 446 | `clock_getres`. | Report the nominal monotonic and realtime resolutions and reject unsupported clock IDs. |
| 447 | Filesystem argument validation. | Reject null path and output pointers in chmod, chown, link, symlink, readlink and unlink. |
| 448 | Native error translation. | Map cross-device, directory and owner-death errors and provide readable messages, including buffer range errors. |
| 449 | Directory stream bounds. | Bound name reads by the native entry size, reject unterminated names, and reuse `getcwd` for relative directories. |
| 450 | Spawn error propagation. | Preserve caller errno, retry interrupted child error reports, and reap a child whose executable cannot load. |

The descriptor and sleep extensions are part of the AArch64 POSIX profile.
The existing RV64 and x86-64 syscall capability limits apply. The frozen
syscall ABI is unchanged.

## Verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-apps.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -Image <current-native-fixture> -PosixRuntime
```

The existing Windows userland workflow runs the expanded POSIX suite. It
waits for successful child completion before exiting the shell and checks
page and file-handle restoration. The regression exercises actual
close-on-exec behavior, successful and failed spawn, cwd buffer boundaries,
directory rewind, clock resolution and a timer-interrupted sleep.

All 169 AArch64 applications built, and the POSIX runtime compiled for RV64
and x86-64 with Clang. The updated AArch64 POSIX test passed locally in QEMU
with four children reaped, zero file handles and the initial page count
restored. All 55 Python regression tests, documentation synchronization,
the frozen syscall ABI check and the 199-capture evidence index passed.
Hosted GitHub Actions and physical Pi 5 verification remain pending.
