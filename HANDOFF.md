# OurOS handoff: 20 pending tasks from plan 562–621

State on 2026-12-30: 33 of 60 tasks in `docs/ouros-plan-562-621.md` are done and
pushed to `main` (last commit `2ecb4dc`). This file lists 20 of the 27 remaining
tasks, the ones that need no decision from the maintainer, in the recommended
order. Each one gives the goal, what exists today, how to build it, how to test
it, and what "done" means. The other 7 are listed at the end.

Read first: `CLAUDE.md` (repository rules, enforced by CI),
`docs/ouros-plan-562-621.md` (the task table, the "Rules for every task" and the
Progress entries of finished tasks), `docs/adr/0006-*` and `docs/adr/0007-*`.
The working ledger with every ruling made so far is
`.superpowers/sdd/ouros-plan-562-621/progress.md` (git-ignored, local only).

This file is a working note: do not commit it. If you want it tracked, move it
under `docs/` and add it to a category in `scripts/docs-index.py`.

---

## Part A · How to work in this repository

### Ground rules (CI fails if you break them)

- Work on `main` directly. No branches, no worktrees, no force-push, no
  `--amend` or other history rewrites. Never commit a private key.
- Never edit any path in `docs/hardware-freeze.json` (Pi-only drivers such as
  `drivers/platform/rp1_*`, `pi5_*`, `drivers/storage/pi5_sd*`, `sdio.c`,
  `brcm_*`, `drivers/usb/pi5_*`, `rng200.c`) or the raw captures in `proofs/`.
  Check with `python scripts/check-hardware-freeze.py`.
- Never remove the 191 ZIPs in `image_files/`, never add `.zip` or `.img` files.
- No Raspberry Pi is available. Every task is proven on the host or on QEMU. Pi
  behaviour goes into the plan's "Pi 5 captures" list as pending, and README
  maturity stays below **works**.
- The shared core (`kernel/process`, `kernel/syscall`, `kernel/scheduler`)
  reaches the CPU only through `include/arch.h`: no inline assembly and no
  frame fields there. Check: `python scripts/check-arch-interface.py`.
- The syscall ABI is append-only (v1.1 is pinned at IDs 0–142). New calls or
  actions go at the end and are reported through `UOS_STATS_ABI_CAPS`. Check:
  `python scripts/syscall-abi.py`.
- Budgets in `docs/kernel-latency-budget.json`, `docs/timer-latency-budget.json`
  and `docs/coverage-floor.json` may only get better.
- A kernel syscall must not touch the calling process record after dispatch
  (exit frees it).
- User programs use `strlcpy`, not `strcpy`. The RV64 freestanding `string.h`
  has only `memcpy`, `memmove` and `memset`, so shared code must not call
  `strlen` and similar there.
- Parser fuzz targets in `tests/parser_fuzz.c` are numbered by position in
  `TARGETS`: append only, and keep them building when parser APIs change.

### Commits

- Subject: `type(scope): summary`, at most 72 characters, no final period.
  Types: feat fix docs test chore refactor perf ci build style revert.
- Body: what changed, why, and how it was tested (real numbers).
- **No `Co-Authored-By` trailer** for any AI. Commits are authored as the
  developer.
- At most 3 subsystems and 1,500 changed code lines per commit. A subsystem is
  the first path part, or the first two for `arch/`, `drivers/`, `kernel/`,
  `user/`. `tests/ docs/ proofs/ include/ .github/ scripts/` are neutral.
  Split big tasks into several commits. Check before pushing:
  `python scripts/check-commit-scope.py HEAD~N..HEAD` must print PASS.
- Formatting-only commits go into `.git-blame-ignore-revs`.
- One task finished → commit(s) → push → CI checks it. Put "N/60" progress in
  the plan's Progress section, not in the subject.

### Before every commit

```
git add <new files>                       # format-code only sees tracked files
python scripts/format-code.py --fix       # pinned clang-format 23.1.5
python scripts/check-sources.py
python scripts/docs-index.py
powershell -File scripts/check-doc-sync.ps1
powershell -File scripts/verify-proof.ps1 -All -Update   # on a tree equal to the commit
python scripts/check-hardware-freeze.py
python scripts/syscall-abi.py
python scripts/check-arch-interface.py    # when the shared core changed
```

- New kernel source file → add it to `scripts/kernel-sources.psd1`.
- New doc → add it to a category in `scripts/docs-index.py`; links must point at
  tracked files.
- New syscall or app → update the counts in `README.md` and `docs/os-status.md`
  (currently 187 programs).
- Feature maturity → edit `docs/feature-status.yml`, then
  `verify-proof.ps1 -All -Update` regenerates `README.md` and
  `docs/feature-status.md`.

### Build and test (Windows)

- Host GCC: `.dist/host-gcc15/mingw64/bin/gcc.exe` (GCC 16.2; MSYS2's gcc is
  broken on this PC). Host suites: `powershell -File scripts/test-host.ps1`.
- All kernel targets before every push (one Pi break happened from a QEMU-only
  switch): `bash build/k565/build-all.sh all` builds rpi5, rpi5-header,
  zero2w, virt, handoff, Clang rpi5-header, Clang handoff, riscv64, x86_64.
  If that helper is missing, run `scripts/build.ps1 -Target <t>` for each.
- Apps: `powershell -File scripts/build-apps.ps1` and
  `powershell -File scripts/build-apps.ps1 -Compiler Clang -ClangDirectory .dist/msys-clang/clang64/bin`.
  One app: `-Only NAME`.
- QEMU tests boot `build/handoff-test/kernel.bin`/`kernel.elf`: rebuild with
  `scripts/build.ps1 -Target handoff-test` first. Most tests take
  `--image IMAGE` (CI uses `build/ci-fixture/work.img`). To try new apps
  without a full image rebuild, copy an image and replace boot FAT files with
  `scripts/image-rpi5-ab.py`'s `Fat.add_file` (there is a local helper
  `build/scratch/fatswap.py IMAGE NAME.ELF=path`).
- Linux equivalents: `make deps`, `make build`, `make test`, `make fuzz`,
  `make checks`.
- Before any recursive delete under `build/`, look for junctions first:
  `Get-ChildItem build -Recurse -Force -Attributes ReparsePoint`. A `.dist`
  junction there gets wiped by `Remove-Item -Recurse`.
- Windows Smart App Control sometimes blocks a fresh test `.exe`: rerun.
- Never run two QEMU guests at once; stop only processes you started.
- Python `Path.write_text` writes CRLF on Windows: write edited files in
  binary mode to keep LF.
- CI: `gh` is logged in as the maintainer (`"/c/Program Files/GitHub CLI/gh.exe"`).
  Job logs: `gh api repos/TharunBabu-05/custom_OS/actions/jobs/ID/logs`.
  Workflow: `.github/workflows/verify.yml`. Its matrix groups include
  userland, network, kernel-memory and kernel-sched. Put long QEMU suites
  where no group passes its time limit, or add a group.

### QEMU test harness facts

- `scripts/test-qemu-memory.py` gives `session(KERNEL, hardware, ram=…)`, whose
  `Console.check(cmd, substring)` and `wait(substring, timeout)` match
  substrings and keep only the last 25 lines.
- `scripts/test-native-tools.py` gives a Guest whose `wait` matches regexes and
  takes `append=` kernel arguments.
- Shell limits: `bg`/`run -t` budget 1..300 s, 4 jobs at once (`waitall`
  reaps them), at most 8 words per command, 127 bytes per console line.
- Env values: at most 128 bytes (`uos_getenv` refuses larger capacities).
- RAMFS `/tmp` files: at most 4 KiB.
- Modern virtio-mmio devices need `-global virtio-mmio.force-legacy=false`.
- Packaged services: `UHTTPD.ELF` (48,800 bytes) and `SSH.ELF` (48,752 bytes)
  must stay at or below 49,152 bytes (`include/package_format.h`).

### Per-task loop

1. Read the task row in the plan and the Progress entries of the tasks it
   builds on.
2. Write the test first (host test in `tests/` + `scripts/test-host.ps1`, or a
   QEMU script in `scripts/`). Run it and watch it fail on today's code.
3. Implement. Keep old tests passing (Upgrade tasks record numbers before
   and after).
4. Run the new test, the related existing tests, the host suites, every
   kernel target and both app builds.
5. Wire the test into `.github/workflows/verify.yml`.
6. Add a Progress entry at the top of the plan's Progress section
   (`- **NNN (date): done; QEMU verified locally, CI pending.**` and then what
   changed, how it was tested with numbers, and what is still open), bump
   "Tasks done: N of 60", and add the Pi capture item if the task changes Pi
   behaviour.
7. Pre-commit checks, scoped commits, push, then watch CI and fix what breaks.

### Known CI state

- userland group, io-pressure test: mixed-load p95 sometimes fails on slow
  runners. Shell-spawn probes wait behind the boot-CPU broker while it runs
  a synchronous OurFS v7 write. Tasks 570 and 587 are the real fix. Do not
  raise the 1.5× budget cap.
- kernel-sched group: `cpu cycle 0x2 10` sometimes fails ("SGI setup or
  restore unverified" / "CPU 2 transition unverified"): the one-second
  `await_phase` budget in `arch/aarch64/boot/smp.c`. Flaky, not reproduced
  locally.

---

## Part B · The 20 tasks (recommended order)

### 1. Task 570 · Put the filesystems on the block queue (Upgrade, extends 554)

**Acceptance.** OurFS v7, FAT32 and swap submit through `block_queue`, with
flush and FUA. VirtIO block and QEMU NVMe complete by interrupt. Sequential
and random throughput is recorded against today, and the v7 `fsync` and
power-cut fixtures pass.

**Today.** `drivers/storage/block_queue.c` exists with tests
`scripts/test-block-queue.ps1` (host) and `scripts/test-block-queue-qemu.py`,
but no filesystem uses it. Filesystems call the synchronous block layer in
`drivers/storage/block.c`. The broker blocks during v7 writes, which causes
the io-pressure CI flake.

**How.**
1. Measure first: add a throughput mode (sequential 4 MiB and random 4 KiB
   reads and writes on v7 over VirtIO block and NVMe) to a QEMU script, and
   record today's numbers.
2. Give `block_queue` a request API with `REQ_FLUSH` and `REQ_FUA` flags and a
   completion callback or wait object. Keep a synchronous wrapper
   (submit + wait) so callers can move one by one.
3. Move the callers: the v7 journal commit (`ourfs_v7_journal.inc`, so the
   commit record is written FUA after a flush), the v7 data and extent
   writes, FAT32 (`filesystem/fat32.c`) and swap (`kernel/memory/`).
4. Interrupt completion: VirtIO block uses the virtio-mmio IRQ (see how
   `drivers/net/virtio_net.c` enabled RX IRQs in task 530), NVMe uses its
   completion-queue interrupt (`qemu_nvme.c`, `nvme_core.c`). Keep polling as
   the fallback when no IRQ is routed.
5. Let the broker submit and return, so a v7 write no longer holds the boot
   CPU's dispatch slot. Rerun the io-pressure test.
6. Pi path: USB mass storage and SD stay on the synchronous path (frozen
   drivers); add "570 over USB/SD" to the Pi captures list.

**Tests.** Extend `test-block-queue-qemu.py` (flush/FUA ordering, IRQ
completions counted, throughput before/after). Run the v7 fsync and power-cut
fixtures (`scripts/` crash-consistency harness), swap, and io-pressure.
CI: kernel-memory group.

**Done when** filesystems and swap go through the queue, the IRQ completion
count is greater than 0 on both devices, the throughput numbers are in the
Progress entry, the power-cut and fsync suites pass, and io-pressure p95
passes.

### 2. Task 587 · Networking on any CPU (Upgrade, finishes 530)

**Acceptance.** Accept, connect, send, receive and close run on any CPU, and
VirtIO-net uses one queue pair per CPU. A four-CPU echo benchmark scales at
least 2.5× over one CPU without a broker round trip per packet.

**Today.** Task 530 part 1 added VirtIO-net receive IRQs and a network worker
kick (`scripts/test-virtio-net-irq-qemu.py`). Socket syscalls go through the
boot-CPU broker. `network/tcp.c` has 4 connection slots.

**How.**
1. Lock the TCP/UDP state (`network/tcp.c`, `udp.c`, `session.c`) with
   per-connection locks plus one table lock, and take lockdep classes for
   them (the `-DebugMemory` lockdep suite must stay clean).
2. Mark the socket syscalls in `kernel/syscall/net.c` as runnable off the
   broker (see how 529 did close/dup2 on any CPU, and the `_Static_assert`s
   on syscall ID ranges in `dispatch.c` and `policy.c`).
3. VirtIO-net multiqueue: negotiate `VIRTIO_NET_F_MQ`, one RX/TX pair per
   CPU, and steer flows by a hash of the 4-tuple. QEMU:
   `-device virtio-net-device,mq=on` (check the mmio transport supports it;
   if not, use per-CPU software queues on one hardware pair and say so).
4. Write a `tcpbench` or `tcpsrv echo` mode with N parallel clients from the
   host, on 1 and on 4 CPUs.

**Tests.** A new `scripts/test-net-smp-qemu.py` with the echo benchmark and the
scaling ratio, plus the existing network group (test-network-services, IPv6,
PKIX, TLS). CI: network group.

**Done when** the ratio is at least 2.5×, the broker per-packet count is 0
(add a counter), and all network suites pass.

### 3. Task 580 · Multicore by default (Upgrade, extends 544 and 545)

**Acceptance.** The shell, services and init run on all CPUs from boot
without `smpstart` or `appmulti`. A CPU can go offline and come back during a
running session, with no stranded thread over 100 cycles.

**How.**
1. Boot: start the secondary CPUs and SGI routes in kernel init (the steps
   `smpstart` and `smpirq on` do today), behind a build switch that keeps the
   old opt-in path for Pi images until a capture exists (plan rule 3).
2. Make the EL0 shell the multi-CPU app shell by default (what `appmulti` /
   `appsmpshell` start today).
3. Change every QEMU test that calls `smpstart`, `smpirq on` or
   `appsmpshell` to accept "already online" (keep the commands as no-ops
   that print the same ready lines).
4. Offline/online stress: a thread migrates off a CPU going offline within
   100 cycles (task 582's `/proc` counters, `scripts/test-smp-lifecycle.py`).
   Consider raising `await_phase`'s one-second budget, which is the source of
   the kernel-sched flake.

**Tests.** `test-smp-lifecycle.py`, `test-fair-smp-qemu.py`, the soak
(`soak-smp-qemu.py --cpus 4`, one iteration), and the full QEMU suite on the
new default. CI: kernel-sched.

**Done when** boot reports all CPUs online with no command, the existing
suites pass on that default, and the offline-during-session test passes.

### 4. Task 613 · RV64 on the shared core (Upgrade, finishes 557)

**Acceptance.** The RV64 layer implements the arch interface and its entry
code saves the new frame. RV64 boots the shared process, syscall and VFS core,
`scripts/test-cross-arch.py` passes on it, and the old RV64 runtime is deleted.

**How.**
1. List the `include/arch.h` functions; implement each under `arch/riscv64/`
   (context switch, user entry/return, page tables (Sv39), TLB/ASID, timer,
   IPI, cache ops, user copy with fault recovery).
2. Rewrite the RV64 trap entry to save the shared frame layout the AArch64
   side uses.
3. Switch the RV64 build in `scripts/kernel-sources.psd1` and the RV64 build
   script from its own process/syscall code to `kernel/process`,
   `kernel/syscall`, `kernel/scheduler`.
4. Run `scripts/test-cross-arch.py` and the sysfuzz conformance file from
   task 615: the 15 inputs where RV64 differed must now match AArch64. Update
   that file.
5. Delete the old RV64 runtime files and their `kernel-sources.psd1` lines.

**Tests.** test-cross-arch, `scripts/test-syscall-fuzz.py` on RV64, the RV64
build, `check-arch-interface.py`. CI: wherever cross-arch runs today.

**Done when** the old RV64 runtime is gone and cross-arch and sysfuzz pass on
RV64 with the shared core.

### 5. Task 614 · x86-64 on the shared core (Upgrade, finishes 558)

Same as 613 for `arch/x86_64/` (4-level paging, PCID if wanted, APIC timer,
IPIs, SYSCALL/SYSRET entry saving the shared frame). In addition, the last
policy difference, refusing to restrict a process that has live threads,
disappears: make the shared core's rule apply to x86-64 too.
Tests: `scripts/test-x86_64.py`, `scripts/test-x86-smp-repeat.py`,
test-cross-arch, sysfuzz on x86-64. **Done when** the old x86-64 runtime is
deleted and those pass. After 613 and 614, plan task 615's conformance item
closes fully.

### 6. Task 571 · VFS caches and a real mount table (Upgrade, extends 552)

**Acceptance.** Reference-counted inodes and a name cache with negative
entries serve every filesystem. Any filesystem can be mounted on any
directory, and symlinks are followed to a depth of 40. Warm lookups on v7
and RAMFS run at least 3× faster, unmount refuses a busy mount, and a
four-CPU rename and unlink stress passes.

**Where.** `filesystem/vfs.c`, `filesystem/namespace.c`, `kfile.c`,
`ramfs.c`, `ourfs_v7.c`, `fat32.c`.

**How.**
1. A `struct vnode` with a refcount, keyed by (mount, inode number); every
   open, cwd and mmap holds a reference.
2. A dentry/name cache hash (parent vnode, name) → vnode or negative entry.
   Invalidate on create, unlink, rename and unmount.
3. A mount table: (mounted-on vnode) → (filesystem, root vnode). The `mount`
   command gains any target directory. Unmount returns `UOS_EBUSY` while any
   vnode of that mount has references.
4. Symlink following with a 40-link limit (`ELOOP`).
5. Benchmark: warm `stat` of a deep path, 10,000 times, before and after.

**Tests.** A host test for the cache (tests/), a QEMU script with the
benchmark, busy unmount, ELOOP, and a four-CPU rename/unlink stress, plus
`test-vfs-local-qemu.py` and the fuzz targets (FAT32, OurFS v7). CI:
kernel-memory or userland.

**Done when** the ≥3× number is in the Progress entry and the stress and the
existing filesystem tests pass.

### 7. Task 572 · OurFS v7 as the only root (Upgrade, finishes 553; needs 571)

**Acceptance.** `/` is OurFS v7 without the RAMFS layer, with a
page-cache-backed tmpfs at `/tmp`. `INIT.ELF` runs as PID 1 and adopts
orphaned processes. Files persist across reboots in QEMU, and a failed root
check falls back to the RAM root with a clear message.

**How.**
1. Root mount selection at boot: a v7 volume found and `fsck` clean → mount
   it at `/`; otherwise RAMFS root and the message
   `root: OurFS v7 check failed (...); using RAM root`.
2. tmpfs at `/tmp` on page-cache pages (lifts the 4 KiB RAMFS file limit
   that several tests work around today, such as the audio ring).
3. PID 1 is `INIT.ELF`; reparent orphans to it and have it reap them.
4. Keep the RAMFS+overlay path selectable for Pi images (rule 3).

**Tests.** A QEMU script that boots twice on one disk image (write a file,
reboot, read it back), corrupts the superblock and checks the fallback
message, and creates an orphan and sees it reaped by PID 1. Run every
existing userland test on the new root. **Done when** these pass and the Pi
capture item is listed.

### 8. Task 568 · Large files on OurFS v7 (Upgrade, finishes 555)

**Acceptance.** A wider logical block index (a v7 feature flag with an
upgrade path for existing volumes) lifts the 128 MiB limit. Delayed
allocation with extent preallocation keeps large files contiguous. A 4 GiB
file on a VirtIO block disk is written, read back and hash-checked, and
`fsck-v7` passes.

**How.** Add an incompat feature bit in the v7 superblock, widen the
logical block field in the extent records (`ourfs_v7_extent_*.inc`), keep
reading old volumes, and have an online upgrade set the bit on first large
write (or an `fsck-v7 --upgrade`). Delayed allocation: buffer dirty pages,
allocate extents at writeback, preallocate in larger runs. Update the host
`fsck-v7` tool, scrub, repair, and the v7 fuzz target (append-only kind).
**Tests:** a host test for the extent math and the upgrade, and a QEMU
script with a sparse 8 GiB VirtIO disk (`qemu-img create -f raw`, never
committed) writing 4 GiB and checking a SHA-256 in chunks. Report the
extents per GiB. CI: kernel-memory (watch the job time; 4 GiB may need a
nightly workflow, with a smaller CI size).

### 9. Task 569 · Map files and load programs from the page cache (Upgrade, finishes 540)

**Acceptance.** `MAP_SHARED` and `MAP_PRIVATE` file mappings and ELF text
use page-cache pages instead of private copies. Eight instances of one
program share their text pages, a shared write survives `msync` and a
reboot, and the crash-consistency harness covers mapped writeback.

**Where.** `filesystem/page_cache.c`, `kernel/process/vm.c` (user VM,
faults), the ELF loader, `kernel/memory` (page frame table, reclaim).

**How.** Page-cache pages get mapping refcounts. A fault on a file VMA maps
the cache page (read-only for PRIVATE until write → COW copy). ELF text
segments become file VMAs. `msync` and reclaim write dirty shared pages back
through the filesystem (block queue after 570). Remember `proc_user_copy`
refuses writes unless the page is `USER_PAGE_RW`.
**Tests:** `tests/user_vm_host.c` cases, and a QEMU script with 8 copies of
one program reporting shared text frames (add a counter to `vmaudit`), plus
mmap-write → msync → reboot → read. Extend the crash harness.

### 10. Task 573 · Transparent compression in OurFS v7 (New)

**Acceptance.** A per-file or per-directory flag stores extents compressed
with `lib/compress.c`. Logs and text compress at least 2:1, random reads stay
correct, and `fsck-v7`, scrub and the crash harness understand compressed
extents.

**How.** A compressed-extent record type (logical length, physical length,
algorithm) in fixed clusters (say 64 KiB logical) so random reads
decompress one cluster; an inherited directory flag; a `chattr`-like command
or `compress` flag in the `fsattr` tool. Updates rewrite whole clusters
(copy-on-write fits v7). Add a fuzz target for the decompressor if it is new
input (append to `TARGETS`). **Tests:** a host test (round trip, random
offsets, corrupted cluster → error, not a crash), and a QEMU script writing a
log and a text corpus and reporting the ratio, then random reads with hashes,
fsck and scrub. Pi capture: "573 on spare media with a power cut".

### 11. Task 586 · Scale TCP (Upgrade; needs 587)

**Acceptance.** The connection table grows on demand from 4 slots to 1024,
with window scaling, SACK, timestamps and CUBIC congestion control. A server
keeps 256 connections and 64 timers in one event set, and bulk throughput
over VirtIO-net is at least 4× today's.

**How.** In `network/tcp.c`: replace the fixed slot array with an allocated
table, hashed by 4-tuple, that grows on demand; add RFC 7323 window scale and
timestamps (also RTT measurement), RFC 2018 SACK (receiver blocks and
sender scoreboard), and RFC 8312 CUBIC. Keep RFC 6528 ISNs
(`tests/tcp_host.c` checks them) and raise the segment size past the
1,280-byte IPv6 minimum when the path allows (ruling from 588). Event sets:
make sure 256 sockets + 64 timers fit in one set (closes 550). **Tests:**
`tests/tcp_host.c` (options negotiation, SACK recovery with drops, CUBIC
window curve), the fuzz TCP target, a QEMU script with a host client
opening 256 connections, and bulk throughput before/after (record both).
CI: network.

### 12. Task 562 · Move the kernel into the upper half (Upgrade, finishes 537)

**Acceptance.** The kernel image, a linear map of RAM, the heap arena and
per-CPU data live in TTBR1, and TTBR0 holds only the current process.
`vmaudit` reports `kernel_pages_in_ttbr0=0`, an EL0 probe of every former
kernel range faults, and the full QEMU suite passes on Cortex-A53 and
Cortex-A76.

**Why it was deferred.** It needs a phys-to-virt conversion of every place
that uses an identity address (DMA buffers, page tables, device MMIO, boot
handoff, `mmu_dma_buffer`, every driver that writes physical addresses into
descriptors). Do it early in your sequence so later tasks don't add more.

**How.**
1. Introduce `phys_to_virt`/`virt_to_phys` (and `dma_addr()`) helpers, used
   everywhere even while they are identity functions. Land that as its own
   commits, with no behaviour change, and run the full suite.
2. Build TTBR1 tables: kernel image at a high VA, the linear map of all
   RAM, the heap arena, per-CPU areas, MMIO in a device window. Set
   `TCR_EL1.T1SZ` and EPD1=0.
3. Link the kernel at the high address (a trampoline runs the early MMU
   enable from the identity map, then jumps high and drops the identity
   map).
4. TTBR0 holds only user mappings; `vmaudit` counts kernel pages in TTBR0.
5. Keep the old layout selectable for Pi builds (rule 3).
6. Add an EL0 probe (`hardentest` or a new app) that touches each former
   kernel range and expects a contained fault.
7. Run everything on `-cpu cortex-a53` and `-cpu cortex-a76`, including
   KASAN (its shadow offset `0x42200000` will move), PAC/BTI, lockdep, and
   `ucrash`/`flightview`/the GDB stub symbol resolution.

Then do **563** (image relocation, see Part C), which depends on this.

### 13. Task 594 · Encrypted home directories (New)

**Acceptance.** Each account's home directory is encrypted with AES-XTS
under a key derived from the login password and wrapped in the keyring.
Another account, or the raw disk, cannot read it. Changing the password
rewraps the key without re-encrypting the data.

**Building blocks.** `lib/aes.c`, `drivers/storage/storage_crypt.c` (an
existing block-level crypt layer: check whether it has XTS), the keyring,
the account/login code. Use a memory-hard KDF if one exists in `lib/`
(otherwise PBKDF2-HMAC-SHA-256 with a high iteration count, documented).
**How.** A random per-home master key; wrapped = AEAD(KDF(password, salt),
master); stored next to the account record. Login unwraps it into the
kernel keyring for that session; the filesystem encrypts that subtree's
data extents with AES-XTS (key = master; tweak = inode + logical block).
`passwd` rewraps only. **Tests:** AES-XTS test vectors (IEEE 1619) in a host
test, and a QEMU script: user A writes a file; user B gets `UOS_EACCES` or
ciphertext; the raw disk image does not contain the plaintext; changing the
password keeps the data readable with the new one and not with the old one.
Security-sensitive: keep keys out of logs and out of `/proc`.

### 14. Task 598 · A real window manager (Upgrade)

**Acceptance.** `guicomp` gains overlapping, movable and resizable windows,
keyboard focus, workspaces and damage-tracked composition. Scripted sessions
match golden screenshots, and moving a window redraws at least 30 frames per
second in QEMU.

**Where.** `user/applications/guicomp.c` and the GUI tests
(`scripts/test-sdk-gui.py`, `test-qemu-devices.py --only desktop*`, `ourgui`).
**How.** A z-ordered window list, a hit-test for title bar and resize edges,
focus-follows-click with keyboard focus on the top window, workspaces
switched by a key chord, and a damage rectangle list so only changed areas
are composed. Add an fps counter that the test reads. **Tests:** a scripted
input session (pointer and keys via QMP or the existing input injection)
with screenshots compared to goldens in `tests/fixtures/` (with a tolerance,
and a script to regenerate goldens), and the fps check. Pi capture: HDMI
with USB keyboard and mouse.

### 15. Task 599 · Unicode text and vector fonts (New)

**Acceptance.** UTF-8 throughout the terminal and toolkit, a scalable
outline-font rasteriser with hinting and anti-aliasing, and fallback for
missing glyphs. Latin, Greek, Cyrillic, CJK and emoji test strings render to
the expected images, and the terminal handles combining characters and wide
glyphs.

**How.** A UTF-8 decoder (reject overlongs and surrogates), a wcwidth table,
a TrueType `glyf` parser (quadratic outlines; a fuzz target appended to
`TARGETS`), a scanline rasteriser with coverage anti-aliasing, simple
hinting (snap to the pixel grid vertically), and a fallback font chain. Fonts
must be openly licensed: record the source and license in `PROVENANCE.md`,
and keep size down (a subset). Terminal (`uterm.c`): cells hold grapheme
clusters, wide glyphs take 2 cells. **Tests:** host rasteriser goldens, and a
QEMU screenshot test of the five scripts.

### 16. Task 600 · A GUI toolkit (New; after 598 and 599)

**Acceptance.** A widget library (buttons, lists, text fields, menus,
layout, keyboard navigation) on `guicomp`. A settings app, the file manager
and a text editor are built on it, and automated input scripts drive each
one.

**How.** A library under `user/runtime/` (retained widget tree, box layout,
focus chain with Tab/Shift-Tab, events), then port or write the three apps.
New apps update the README/os-status program counts. **Tests:** host tests of
layout and focus, and QEMU input scripts per app checking state and
screenshots.

### 17. Task 602 · Better input and displays (Upgrade)

**Acceptance.** VirtIO tablet and multi-touch input with gestures, a
virtio-gpu cursor plane, and two displays from EDID with hotplug.
Pointer-driven test scripts pass, and a window moves between displays.

**How.** virtio-input (absolute axes, MT slots) on virtio-mmio
(`-device virtio-tablet-device`, `virtio-multitouch-device`), a gesture
recogniser (tap, pinch, two-finger scroll) in user space, virtio-gpu
`UPDATE_CURSOR`/`MOVE_CURSOR` on the cursor queue, `max_outputs=2` with
`GET_DISPLAY_INFO` and `GET_EDID` and config-change events for hotplug.
Remember `-global virtio-mmio.force-legacy=false`. **Tests:** a QEMU script
injecting pointer and touch events (QMP `input-send-event`), a cursor
position check, a two-head setup with a window moved across.

### 18. Task 603 · A useful web browser (Upgrade; needs 590, done)

**Acceptance.** `ubrowse` gets a standards-based HTML5 tokenizer and tree
builder, CSS selectors and box layout (block, inline and flex basics), PNG
and JPEG images, and HTTPS through task 590. Twenty test pages render to
golden images.

**How.** Follow the WHATWG tokenizer state machine and a reduced tree
builder (insertion modes for common documents), CSS parser + selector
matching + cascade, layout (block, inline line boxes, basic flex), PNG
(zlib inflate exists? check `lib/compress.c`) and baseline JPEG decoders.
Fetch through the TLS client with the PKIX trust store. Add fuzz targets for
the HTML, CSS, PNG and JPEG parsers (append to `TARGETS`). **Tests:** twenty
pages served by a host HTTPS server (like `test-pkix-qemu.py` does), with
screenshot goldens.

### 19. Task 604 · A complete C compiler (Upgrade)

**Acceptance.** `ucc` handles C11: structs, unions, floating point,
variadic functions, `switch`, designated initialisers, with register
allocation and basic optimisation. It compiles 30 OurOS user programs that
pass their tests, and builds itself into a second-stage compiler with
identical output.

**How.** Extend `user/applications/ucc.c` step by step, each with host tests
(compile on the host build of ucc, run the output in QEMU or an AArch64
emulator path that exists today): types and layout (AAPCS64 struct
passing), FP (`d` registers), varargs (`va_list` per AAPCS64), switch
tables, designated initialisers, then linear-scan register allocation and
constant folding/dead code. Pick 30 small programs in `user/applications/`
and add a script that compiles each with ucc and runs its test. Self-host:
ucc compiles ucc (stage 2), stage 2 compiles ucc (stage 3), and stage 2 and
stage 3 are byte-identical.

### 20. Task 610 · VirtIO devices for OurHV guests (Upgrade)

**Acceptance.** OurHV emulates VirtIO block, net and console for its
guests, and runs guests with up to four vCPUs. An OurOS guest boots from its
own disk, reaches the network and survives a checkpoint and restore.

**How.** In the OurHV host (see `scripts/test-ourhv-qemu.py` for where it
lives): trap guest MMIO in a virtio-mmio window, implement the queues for
block (backed by a host file), net (bridged through `network/hv_nat.c`) and
console; vCPU threads up to 4 with SGI emulation (OurHV has SGI pending
registers from the CI repair); checkpoint = vCPU state + guest RAM +
device state to a file (reuse task 579's format ideas). **Tests:** extend
`test-ourhv-qemu.py`: guest boots from its disk, pings or fetches over the
NAT, 4 vCPUs reported, checkpoint → restore → continues. Nested
virtualisation in QEMU needs `-machine virt,virtualization=on`; check the
job time in CI.

---

## Part C · The other 7 remaining tasks

**563 · Relocate the kernel image at boot (after 562).** Link the kernel
position-independent (`-fpie`, `-Wl,-pie`, apply `R_AARCH64_RELATIVE`
relocations in early boot), pick a 2 MiB-aligned base from the boot entropy
(the same source as the stack guards; `kernel/memory/hardening.c` warns
when only the timer seed exists and KASLR must report the same way). Two
boots report different bases; crash reports, `ucrash`, `flightview` and the
GDB stub subtract the slide; no kernel address reaches EL0 in the release
profile (scan `/proc` and syscall outputs in a test).

The six below need a decision from the maintainer (Tharun Babu) before they
can be finished. Ask, don't guess:

- **592 · SSH for daily use.** SSH.ELF is now 48,752 bytes (under the 49,152
  limit, through `-Oz` and a shared key loader rather than the plan's shared
  crypto library). Open: Ed25519 host and user keys, `direct-tcpip`
  forwarding, agent forwarding, and OpenSSH interop
  (`scripts/test-ssh-interop.py`). Decision needed: raise the package member
  limit, or add shared libraries, because the new features won't fit
  otherwise.
- **593 · Signed programs by default.** Needs the maintainer's release
  signing key and recovery-key policy. `image-rpi5.ps1 -Locked
  -ExecSigningKey KEY` already builds an enforcing image. Never commit a
  private key.
- **596 · doas-style privilege delegation.** Needs a kernel elevation-path
  design (who verifies the signed policy, how rights end with the command);
  security-sensitive, so design review first.
- **609 · Full Lua environment.** Decision: vendor Lua 5.4 (MIT; record it in
  PROVENANCE.md) or extend the existing `ulua.c` implementation.
- **612 · VirtIO vsock.** Decision: QEMU's virtio-vsock needs vhost-vsock,
  which Windows hosts lack. Choose Linux-only CI or a different transport.
- **581 · Tickless with one runnable thread.** Decision on the accounting
  approach and on the Pi path; interacts with 580 and the timer-latency
  budget.

---

## Part D · After each task: definition of done

- [ ] New test written first and seen failing on the old code; now passing.
- [ ] Related existing tests pass (record before/after numbers for Upgrades).
- [ ] `scripts/test-host.ps1` passes; all 9 kernel targets build; apps build
      with GCC and Clang.
- [ ] Test wired into `.github/workflows/verify.yml` in a group that stays
      within its time limit.
- [ ] Plan Progress entry added, "Tasks done: N of 60" bumped, Pi capture
      item added if Pi behaviour changed, `docs/feature-status.yml` updated if
      maturity changed.
- [ ] README.md / os-status.md counts updated for new apps or syscalls.
- [ ] All pre-commit checks pass; commits scoped (≤ 3 subsystems, ≤ 1,500
      lines), subject format right, no AI co-author trailer.
- [ ] Pushed to `main`; CI result checked and any failure fixed in a
      follow-up commit (never by rewriting history).
