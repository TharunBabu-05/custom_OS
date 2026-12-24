# Rules for working on OurOS

## Project
- OurOS is an open-source OS that Tharun Babu created and maintains (MIT). He is the
  only developer today; outside contributors are welcome. Keep "Tharun Babu and
  OurOS contributors" in LICENSE.
- No Raspberry Pi or other board is available. Nothing can be verified on hardware.
  Every task needs a host or QEMU acceptance test. List Pi 5 captures separately as pending.
- Current kernel work follows docs/kernel-plan-522-561.md, ADR 0006 (staged kernel
  concurrency) and ADR 0007 (one shared core for all three architectures).

## Never do
- Never rewrite git history or force-push. Never commit a private key.
- Never edit paths in docs/hardware-freeze.json (Pi-only drivers) or the raw UART
  captures in proofs/. CI fails on frozen paths: python scripts/check-hardware-freeze.py
- Never remove the 191 tracked ZIPs in image_files/ or add new .zip/.img files.
- Before any recursive delete under build/, check for links first:
  Get-ChildItem build -Recurse -Force -Attributes ReparsePoint
  scripts/test-reproducible.ps1 and reproduce-release.py create a .dist junction there,
  and Windows PowerShell's Remove-Item -Recurse follows it and wipes .dist.
- Do not work in the same checkout while another agent is working in it.

## Workflow
- Work directly on the main branch. Do not create branches or worktrees. Only one AI
  agent works on this repository at a time, so there is nothing to isolate.
- Commit each finished task on main and push after each finished batch so CI checks it.

## Commits (CI enforces these)
- Subject: `type(scope): summary`, at most 72 characters, no final period. Types:
  feat fix docs test chore refactor perf ci build style revert. The body says what
  changed, why, and how it was tested.
- At most 3 subsystems and 1,500 changed code lines per commit
  (python scripts/check-commit-scope.py HEAD). Split large tasks. If one change
  truly cannot be split, add a `Scope-Exception: <reason>` trailer.
- No `Co-Authored-By` trailer for AI assistants: commits are authored as the developer.
- Format C first: python scripts/format-code.py --fix (pinned clang-format 23.1.5).
  It only sees tracked files: `git add` a new C file before running --fix.
- Formatting-only commits go into .git-blame-ignore-revs.

## Before every commit
python scripts/format-code.py; python scripts/check-sources.py; python scripts/docs-index.py;
powershell -File scripts/check-doc-sync.ps1; powershell -File scripts/verify-proof.ps1 -All
- New kernel source files: add them to scripts/kernel-sources.psd1.
- Kernel code that runs a system call must not touch the calling process record after
  dispatch: exit and thread exit free it (KASAN-lite found one such read).
- The shared core (kernel/process, kernel/syscall, kernel/scheduler) reaches the CPU only
  through include/arch.h. No inline assembly or frame fields there; check with
  python scripts/check-arch-interface.py (needs clang and the Arm GNU toolchain).
- New docs: add a category in scripts/docs-index.py. Links must point at tracked files.
- New syscalls or apps: update the counts in README.md and docs/os-status.md.
  The syscall ABI is append-only (python scripts/syscall-abi.py).
- Feature maturity: edit docs/feature-status.yml, then run
  verify-proof.ps1 -All -Update. README.md and docs/feature-status.md are generated from it.

## Build and test on Windows
- Host suites: powershell -File scripts/test-host.ps1. On this PC MSYS2's gcc is
  broken; use .dist/host-gcc15/mingw64/bin/gcc.exe (it now contains GCC 16.2).
- scripts/test-shell-qemu.ps1 boots build/handoff-test/kernel.bin, not the image's
  kernel: rebuild with scripts/build.ps1 -Target handoff-test first.
- Windows Smart App Control sometimes blocks a freshly built test .exe; rerun it.

## Changes from December 23–24 that affect the 522–561 plan
- proc_user_copy() (kernel/process/vm.c) refuses writes unless the page is
  USER_PAGE_RW at copy time. Copy faults are recorded in one atomic owner slot and
  stopped in proc_settle_copy_fault(). Batches 7–8 (sleeping syscalls, syscalls on any
  CPU): one slot holds only one victim. A second process faulting at the same time is
  counted but not stopped. Make this per-CPU or per-thread.
- kernel/syscall/dispatch.c and policy.c have _Static_asserts pinning the syscall ID
  ranges the dispatcher routes on. Keep them true if routing changes.
- kernel/memory/hardening.c prints a warning when stack guards come from the
  guessable timer seed (no firmware rng-seed). Batch 10 KASLR should use the same
  entropy source and report the same way.
- TCP ISNs follow RFC 6528 (network/tcp.c). tests/tcp_host.c checks it.
- User programs use strlcpy (user/runtime/libc.c), not strcpy.
- Parser fuzzing: tests/parser_fuzz.c with scripts/fuzz-parsers.py covers ELF, TLS,
  SSH, DNS, firewall, USB, HTTP, DHCP, TCP, FAT32 and OurFS v7. The target's position
  in TARGETS is its FUZZ_KIND, so append only. Keep the targets building when
  parser APIs change (batch 13 VFS and block work).
- Published images run unsigned ELFs. image-rpi5.ps1 -Locked -ExecSigningKey KEY
  builds an enforcing image.
- Linux: make deps, make build, make test, make fuzz, make checks.

## Known CI state
- Pre-existing failure: SSH.ELF is 49,648 bytes, over the 49,152-byte v2 package
  member limit (include/package_format.h, also checked on the device). The fix is
  waiting for the maintainer's decision.
- Flaky: scripts/test-smp-lifecycle.py sometimes fails with "CPU 2 transition
  unverified" under load (arch/aarch64/boot/smp.c await_phase, one-second budget).
  Batch 11 (CPU offline/online) touches this code.
- .dist/host-gcc15 now contains GCC 16.2, not 15.
