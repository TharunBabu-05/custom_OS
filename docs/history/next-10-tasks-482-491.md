# Tasks 482–491 — POSIX, dynamic SDK and self-hosting

> Historical record, moved to `docs/history/` on 2026-12-23. It describes work as it stood at the time. For the current state, see [os-status.md](../os-status.md) and the [documentation index](../README.md).

This batch extends the existing ABI v1.1 runtime and preserves frozen syscall
numbers and error values. The table records the boundaries of implementation
and local qualification.

| Task | Implementation and acceptance status |
| --- | --- |
| 482 | Partial. The existing AArch64 allocator and stream locks and thread-local errno passed four-CPU concurrent allocation, shared stream, private fopen and strerror checks. RV64 and x86_64 remain single-threaded POSIX profiles, with no per-thread TLS acceptance. |
| 483 | Partial. The SDK exports default pthread mutexes, conditions, rwlocks, once, self/equal and AArch64 create/join/detach. Join preserves pointer return values. The four-CPU condition and detached-thread cleanup fixture passed. Native creator-owned thread lifecycle, thread attributes, fairness testing and portable thread creation remain open. |
| 484 | Partial. Level-triggered poll, null-mask ppoll and select distinguish invalid descriptors, readiness and hangup on all three targets. Regular files, duplicate/negative descriptors and AArch64 pipes passed. Atomic signal-mask waits, POSIX nonblocking descriptor status, and the complete pipe/TCP/timer adapter matrix remain open. |
| 485 | Partial. IPv4/IPv6 socket address structures, endian conversion, address parsing and formatting, numeric getaddrinfo and freeaddrinfo passed extracted-SDK checks on all three targets. Native numbered TCP write shutdown is exposed. Internet socket creation and configuration through POSIX, DNS resolution, other shutdown modes and full POSIX TCP interoperability remain open. |
| 486 | Partial. AArch64 foreground terminal mode round trip, isatty, window-size ioctl and file rejection passed. Raw mode supports TCSANOW, ICANON, ECHO, ISIG and OPOST with VMIN=1 and VTIME=0. Atomic sigsuspend passed with a pending signal and timer delivery, including restoration of the previous mask. Configurable character timing and complete PTY/job-control parity across architectures remain open. |
| 487 | Implemented and locally QEMU-verified. The SDK includes AArch64 LIBC.SO and LD-OUROS.SO and RV64/x86_64 libuos.so, with build.py --shared and OurOS::Shared CMake linkage. Static and shared native executable samples booted on all three targets. Signed package compatibility checks accept `abi_minor=0` and `abi_minor=1` with `abi=1` and reject future minor requirements. |
| 488 | Implemented (self-contained runtime loader). `user/runtime/posix/dlfcn.h` and `user/runtime/dlfcn.c` implement bounded ELF64 `ET_DYN` `dlopen`/`dlsym`/`dlclose`/`dlerror` using `UOS_MAP_JIT` one-way W^X sealing (`RX`), read-only protection (`R`), `DT_HASH` symbol bounds and architecture `RELATIVE` relocations, rejecting `PT_INTERP`, `DT_NEEDED` and `PF_W\|PF_X`. Host unit verification covers valid loading, symbol lookup, refcounting and malformed rejections; signed plugin execution policy remains open. |
| 489 | Partial. The typed on-device compiler implements forward/backward goto, per-function labels and undefined/duplicate label rejection. The QEMU goto fixture compiled and executed successfully. Bitfields, multidimensional arrays, larger frames and self-bootstrap qualification remain open. |
| 490 | Partial. The pinned external Yxml source builds against an extracted standalone SDK, runs against independent XML fixtures, and is signed as an architecture-qualified catalog with a compatibility manifest and license. All three QEMU targets installed the signed executable to /data through the SDK installer, executed it, and removed it. Network pkgget acquisition of the external utility across all targets remains open. |
| 491 | Implemented for the freestanding C/C++ subset. Extracted-SDK CMake/Ninja static and shared examples (`OurOSConfigVersion.cmake` updated to `1.1`), Meson cross-file builds, C++17 sample, integer-format header and snapshot-backed QEMU launcher passed locally on AArch64, RV64 and x86_64. The compiler supplies stdbool.h, stddef.h, stdint.h and limits.h. The SDK supplies inttypes.h. |

## Verification

- AArch64 kernel and application builds, RV64 and x86_64 builds.
- Four-core AArch64 POSIXCHK concurrency and pthread fixture, with clean
  descriptor and page accounting in the shell verification profile.
- POSIXCHK signal, pipe/fork/exec, SCM_RIGHTS, file lock, readiness and tty tests.
- Extracted SDK native static/shared, POSIX core, numeric networking,
  integer-format and C++17 executable checks on all three architectures.
- Extracted SDK CMake and Meson builds, upstream Yxml token validation,
  signed install, execution and removal on all three architectures.
- Native compiler goto execution and undefined-label rejection.
- Sanitized native process, scheduler, futex, local socket and timer suites,
  ABI freeze, documentation evidence and Python syntax checks.

The local SDK artifacts, matrix and UART logs are generated under
`build/batch3-verified/` and the other `build/batch3-*/` directories.
GitHub Actions qualification of this change is pending.
