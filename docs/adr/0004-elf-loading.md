# 0004 Validate static and dynamic ELF before execution

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

OurOS loads static executables, position-independent executables (PIE), dynamic executables with `LD-OUROS.SO` + `LIBC.SO`, and runtime plugins (`<dlfcn.h>`). Malformed headers, overlapping `PT_LOAD` segments, out-of-bounds relocations or simultaneous write+execute (`PF_W|PF_X`) pages expose the kernel and EL0 processes to memory corruption and arbitrary code injection.

## Decision

Validate ELF class, endianness, target machine (`EM_AARCH64`, `EM_RISCV`, `EM_X86_64`), header sizes, `PT_LOAD` alignment, non-overlap, integer overflow bounds and `p_filesz <= p_memsz` before mapping any segment (`kernel/process/elf_app.c`, `scripts/build-apps.ps1`). Enforce strict W^X on all user mappings: `kernel/process/user_vm.c` restricts `UOS_PROT_EXEC` transitions on anonymous memory to bounded `UOS_MAP_JIT` regions (`JIT_MAX_PAGES=16`) that start `RW` and seal one-way to `RX` via `uos_mprotect()`.

Runtime `dlopen()` (`user/runtime/dlfcn.c`, `user/runtime/posix/dlfcn.h`) applies the same bounds: it accepts self-contained `ET_DYN` objects without `PT_INTERP` or `DT_NEEDED`, rejects `PF_W|PF_X`, validates `DT_HASH`/`DT_SYMTAB`/`DT_STRTAB` inside mapped spans, accepts only architecture-specific `RELATIVE` relocations before sealing, and protects read-only segments to `UOS_READ` and executable segments to `UOS_READ|UOS_PROT_EXEC`.

On profiles enforcing signed execution, the loader verifies the executable and each loaded dependency against the configured trust policy (`lib/pinned_cert.c`, `kernel/syscall/security.c`).

## Alternatives considered

- **Permitting `RWX` anonymous mappings for JIT or plugins:** rejected because it weakens exploit mitigation across all three architectures.
- **Lazy PLT binding inside `dlopen()`:** rejected because resolving symbols eagerly (`RTLD_NOW`) keeps runtime code pages immutable after sealing.

## Consequences

- Static, dynamic, PIE and plugin loading maintain separate verification paths (`tests/jit_wx.c`, `DYNCHK.ELF`, `PIECHK.ELF`, `tests/dlfcn_host.c`).
- Runtime plugins exceeding `JIT_MAX_PAGES` (64 KiB executable text) or requiring external `DT_NEEDED` libraries are rejected with `dlerror()`.
