# OurOS plan · tasks 562–621

These 60 tasks take OurOS from a capable research kernel to a system that
holds up as a daily environment: a complete kernel address space, disk-backed
storage at scale, a fuller POSIX process model, networking that serves real
clients, a desktop with real text and sound, a self-hosting developer
platform, three architectures on one core, and continuous reliability
checks. Each task is marked:

- **New**: a feature OurOS does not have today (25 tasks).
- **Upgrade**: an existing feature taken further, often the open part of a
  task from [the kernel plan](kernel-plan-522-561.md) (35 tasks). The task
  names what it builds on.

Every task can be built and verified on the host or in QEMU now. Raspberry
Pi 5 captures are listed [at the end](#pi-5-captures-when-hardware-returns)
and become acceptance once hardware is available again.

## Starting point

After tasks 522–561 (see that plan's Progress section for details):

- **Kernel.** Per-thread kernel stacks and kernel waits. A fair class, a
  fixed-priority real-time class and EDF. Tickless idle when the UART
  receive interrupt is on. CPU offline and online, 64 threads per process,
  signals with SIGSEGV fault addresses, `SA_RESTART` and SIGCHLD. Real,
  effective and saved IDs, event sets, per-process resource limits and a
  user-space `INIT.ELF`.
- **Memory.** A page frame table, a page cache for clean OurFS v7 pages,
  watermark reclaim, encrypted swap, an OOM policy, 16-bit ASIDs, a balanced
  region tree, and opt-in transparent 2 MiB blocks. The kernel is still
  identity mapped in TTBR0. On QEMU builds only the heap and kernel stacks
  are placed at a random base.
- **Storage.** RAMFS `/` with an optional OurFS v7 overlay. FAT32 lookups are
  cached. A block request queue exists but no filesystem uses it yet. kfile
  offsets are 64-bit, but an OurFS v7 file stops at 128 MiB.
- **Network.** TCP with four connection slots, TLS 1.3 (P-256, X25519,
  ChaCha20-Poly1305, PSK resumption), SSH with SFTP, DHCP, DNS, mDNS, partial
  IPv6, a firewall and a VirtIO-net receive interrupt.
- **Portability.** The shared core compiles for RV64 and x86-64 through
  their arch headers, but both still run their own process and syscall code.
- **Quality.** In-kernel unit tests, parser fuzzing, latency budgets, a host
  coverage floor (79.4 %), and a 10-minute four-CPU soak in CI.
- **Known CI failure.** `SSH.ELF` is 49,648 bytes, over the 49,152-byte v2
  package member limit (task 592).

## Rules for every task

1. **Verifiable now.** Each task adds a host or QEMU test that fails before
   it and passes after it, and wires that test into CI. Long QEMU suites
   join the `kernel-memory` or `kernel-sched` matrix groups, or a new group,
   so no group passes its job time limit.
2. **Upgrades keep their old tests.** An Upgrade task keeps every existing
   test of the feature passing. It records numbers before and after the
   change in its Progress entry.
3. **Pi 5 safety.** A change to the Pi 5 boot path (MMU layout, exception
   entry, console, interrupt setup) keeps the previous path selectable at
   build time until a Pi capture exists. README maturity stays below
   **works** until then.
4. **Frozen drivers stay frozen.** Paths in
   [`hardware-freeze.json`](hardware-freeze.json) are not changed. New
   device support targets QEMU devices (VirtIO, NVMe, Intel HDA).
5. **ABI.** v1.1 numbers and meanings never change. New calls and actions
   are appended and reported through `UOS_STATS_ABI_CAPS`
   ([ADR 0001](adr/0001-syscall-abi.md)).
6. **Budgets only improve.** [`kernel-latency-budget.json`](kernel-latency-budget.json),
   [`timer-latency-budget.json`](timer-latency-budget.json) and
   [`coverage-floor.json`](coverage-floor.json) may move only in the
   better direction.
7. **One core.** Kernel features land in the shared core
   ([ADR 0007](adr/0007-portable-kernel.md)). New programs update the counts
   in README.md and os-status.md.
8. **Reviewable commits.** Split each task into commits that pass
   `scripts/check-commit-scope.py`.

## Batch 15 · Kernel address space and memory safety

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 562 | Upgrade | Move the kernel into the upper half (finishes 537). | The kernel image, a linear map of RAM, the heap arena and per-CPU data live in TTBR1, and TTBR0 holds only the current process. `vmaudit` reports `kernel_pages_in_ttbr0=0`, an EL0 probe of every former kernel range faults, and the full QEMU suite passes on Cortex-A53 and Cortex-A76. |
| 563 | Upgrade | Relocate the kernel image at boot (finishes 538). | The kernel links as a position-independent image, picks a 2 MiB-aligned base from the boot entropy and relocates itself. Two boots report different image bases. Crash reports, `ucrash`, `flightview` and the GDB stub still resolve symbols, and no kernel address reaches EL0 in the release profile. |
| 564 | Upgrade | Read-only after init, PAC and BTI (finishes 559). | Page tables, vectors, the syscall table and data marked `ro_after_init` become read-only once boot finishes; RAM blocks are split where needed. On QEMU `-cpu max` the kernel is built with `-mbranch-protection=standard` and enables PAC and BTI. `hardentest` also writes `ro_after_init` data, forges a return address and branches to a non-landing pad, and each one faults and is contained. |
| 565 | New | Generic address sanitizer for the whole kernel. | `-DebugMemory` builds shadow the stack, globals and page allocator as well as the heap. Twelve seeded bugs (overflow, use after free, use after return, double free) are each reported with the faulting access and an allocation backtrace, and the normal build is unchanged. |
| 566 | New | Kernel data race detector. | A KCSAN-style watchpoint sampler in `-DebugMemory` builds reports unsynchronised conflicting accesses between CPUs. A seeded race in a test module is found within 60 s on four CPUs, and the existing four-CPU suites report no race. |
| 567 | Upgrade | Turn transparent 2 MiB blocks on by default (extends 541). | Reclaim splits a block into pages before swapping it, and a background pass collapses fully populated aligned regions back into blocks. With the policy on, the swap, reclaim and OOM tests pass, and a 64 MiB fill keeps its 10× speedup. |

## Batch 16 · Storage at scale

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 568 | Upgrade | Large files on OurFS v7 (finishes 555). | A wider logical block index (a v7 feature flag with an upgrade path for existing volumes) lifts the 128 MiB limit. Delayed allocation with extent preallocation keeps large files contiguous. A 4 GiB file on a VirtIO block disk is written, read back and hash-checked, and `fsck-v7` passes. |
| 569 | Upgrade | Map files and load programs from the page cache (finishes 540). | `MAP_SHARED` and `MAP_PRIVATE` file mappings and ELF text use page-cache pages instead of private copies. Eight instances of one program share their text pages, a shared write survives `msync` and a reboot, and the crash-consistency harness covers mapped writeback. |
| 570 | Upgrade | Put the filesystems on the block queue (extends 554). | OurFS v7, FAT32 and swap submit through `block_queue` with flush and FUA. VirtIO block and QEMU NVMe complete by interrupt. Sequential and random throughput is recorded against today, and the v7 `fsync` and power-cut fixtures pass. |
| 571 | Upgrade | VFS caches and a real mount table (extends 552). | Reference-counted inodes and a name cache with negative entries serve every filesystem. Any filesystem can be mounted on any directory, and symlinks are followed to a depth of 40. Warm lookups on v7 and RAMFS run at least 3× faster, unmount refuses a busy mount, and a four-CPU rename and unlink stress passes. |
| 572 | Upgrade | OurFS v7 as the only root (finishes 553). | `/` is OurFS v7 without the RAMFS layer, with a page-cache-backed tmpfs at `/tmp`. `INIT.ELF` runs as PID 1 and adopts orphaned processes. Files persist across reboots in QEMU, and a failed root check falls back to the RAM root with a clear message. |
| 573 | New | Transparent compression in OurFS v7. | A per-file or per-directory flag stores extents compressed with `lib/compress.c`. Logs and text compress at least 2:1, random reads stay correct, and `fsck-v7`, scrub and the crash harness understand compressed extents. |

## Batch 17 · Processes and POSIX

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 574 | Upgrade | Sessions, process groups and a controlling terminal (finishes 551). | `setsid`, `setpgid` and `tcsetpgrp` exist, the shell runs full job control (`jobs`, `fg`, `bg`, Ctrl+Z), and a background job reading the terminal gets SIGTTIN. `ps` and `top` show the group, session, limits and CPU times. |
| 575 | Upgrade | Complete POSIX threads (finishes 547). | Condition variables, read-write locks, barriers, thread-specific keys, `pthread_once` and cancellation points. The libc and POSIX suites pass with eight threads hammering stdio and malloc, and a 64-thread condition-variable stress passes on four CPUs. |
| 576 | Upgrade | Richer signals (extends 548). | `SA_SIGINFO` handlers get a `siginfo_t` (sender, code, fault address). Queued real-time signals arrive in order through `sigqueue`, and a signal can be read as an event-set source. A conformance suite of 40 cases passes. |
| 577 | New | Capability sandbox for programs. | A program can declare, or have imposed, a list of allowed paths and system-call groups, in the manner of pledge and unveil, and the kernel enforces it for the process and its children. Twenty escape attempts (path traversal, symlinks, exec, IPC, sockets) are refused and audited. |
| 578 | New | Shared memory between processes. | `shm_open`, `memfd_create` and process-shared mutexes and condition variables on futexes. Two processes pass 1 GiB through a ring in shared memory with no copies in the kernel, and a holder that dies releases a robust mutex. |
| 579 | New | Process checkpoint and restore. | A stopped process (memory, registers, descriptors for files, pipes and timers) can be saved to a file and restored in a new boot. A counter program checkpointed at 1000 resumes and continues from 1000 after a QEMU restart. Processes with sockets are refused with a clear error. |

## Batch 18 · Scheduling, CPUs and resources

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 580 | Upgrade | Multicore by default (extends 544 and 545). | The shell, services and init run on all CPUs from boot without `smpstart` or `appmulti`. A CPU can go offline and come back during a running session, with no stranded thread over 100 cycles. |
| 581 | Upgrade | Stop the tick with one runnable thread (finishes 543). | A CPU running one thread drops to at most 2 timer interrupts per second, and CPU time is still charged exactly. Interactive shells and network sessions idle tickless with interrupt-driven input. |
| 582 | Upgrade | Measure balance and fairness on four CPUs (finishes 542 and 544). | With mixed weights on four CPUs each process gets its share within 5 % over 10 s. Eight CPU-bound and eight interactive processes keep every CPU above 90 % busy, with an interactive p99 wakeup under 2 ms. |
| 583 | Upgrade | One hierarchy for resource controls (extends the resource groups). | Groups gain `cpu.weight`, `memory.max` and `memory.high` with reclaim, `pids.max` and `io.weight`, managed by a `cgctl` tool. Each limit returns its documented error or throttles, and the existing group tests pass. |
| 584 | New | CPU idle states. | Idle CPUs choose between WFI and PSCI `CPU_SUSPEND` by predicted idle length, and residency is reported per CPU and state. Timer latency stays within budget, and an idle four-CPU guest spends at least 90 % of its time in the deepest state. |
| 585 | New | Lockup and hang detection. | A per-CPU watchdog reports a CPU that has not scheduled for 2 s (soft lockup) or taken a timer interrupt for 5 s (hard lockup), with the stuck backtrace. Seeded hangs are each reported, and the soak shows no false report in an hour. |

## Batch 19 · Networking

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 586 | Upgrade | Scale TCP. | The connection table grows on demand from 4 slots to 1024, with window scaling, SACK, timestamps and CUBIC congestion control. A server keeps 256 connections and 64 timers in one event set (closes 550's open item), and bulk throughput over VirtIO-net is at least 4× today's. |
| 587 | Upgrade | Networking on any CPU (finishes 530). | Accept, connect, send, receive and close run on any CPU, and VirtIO-net uses one queue pair per CPU. A four-CPU echo benchmark scales at least 2.5× over one CPU without a broker round trip per packet. |
| 588 | Upgrade | Complete IPv6. | SLAAC, DHCPv6, neighbour discovery with a real cache, ICMPv6 path MTU, and dual-stack sockets. A dual-stack QEMU network passes TCP, UDP, DNS and HTTP over IPv6 alone, and over IPv4 alone. |
| 589 | New | A WireGuard-compatible VPN. | `utun` carries a Noise IK tunnel with X25519, ChaCha20-Poly1305 and BLAKE2s. It passes the protocol's published test vectors, and two OurOS guests exchange TCP traffic through the tunnel, with handshake and rekey. |
| 590 | Upgrade | TLS for the open web. | Full PKIX path validation (expiry, name constraints, key usage) against a public root bundle with revocation by CRL. RSA-PSS, RSA PKCS#1 v1.5 and Ed25519 signatures, and client certificates. The client accepts a test server's real chain and rejects expired, revoked and misissued ones. |
| 591 | New | Time zones and continuous time sync. | A compact tz database, `TZ` support in libc, and an NTP client that disciplines the clock rate rather than stepping it. Over 30 minutes in QEMU against a host NTP server the offset stays under 5 ms after convergence, and local times are correct across a DST change. |

## Batch 20 · Security and trust

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 592 | Upgrade | SSH for daily use. | Ed25519 host and user keys, `direct-tcpip` port forwarding and agent forwarding. `SSH.ELF` gets back under the 49,152-byte package member limit by moving shared cryptography into a library, so the existing CI failure clears. OpenSSH on the host logs in, forwards a port and copies files with SFTP. |
| 593 | Upgrade | Enforce signed programs by default. | Release images run only signed ELFs (today's `-Locked` mode becomes the default), with a signed revocation list for withdrawn packages and a recovery path that stays usable. Unsigned, revoked and tampered programs are refused and audited. |
| 594 | New | Encrypted home directories. | Each account's home directory is encrypted with AES-XTS under a key derived from the login password and wrapped in the keyring. Another account, or the raw disk, cannot read it. Changing the password rewraps the key without re-encrypting the data. |
| 595 | Upgrade | Remote attestation. | A verifier gets a quote over TLS, signed by a device key, of the measured boot chain and loaded packages. It is accepted for a known-good image and rejected for each of five tampering cases. |
| 596 | New | Authenticated privilege delegation. | A `doas`-style tool runs a command with another account's rights under a signed policy file, after password or key confirmation, and logs every use to the audit chain. Ten policy and confusion cases behave as specified, and the granted rights cannot outlive the command. |
| 597 | New | Runtime security monitor. | Rules over the new tracepoints (exec, file access, privilege changes, network connections) raise alerts into the audit log, such as a shell spawned by a network service. Twelve attack scripts are detected with no false alarm during the soak. |

## Batch 21 · Desktop, graphics, input and audio

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 598 | Upgrade | A real window manager. | `guicomp` gains overlapping, movable and resizable windows, keyboard focus, workspaces and damage-tracked composition. Scripted sessions match golden screenshots, and moving a window redraws at least 30 frames per second in QEMU. |
| 599 | New | Unicode text and vector fonts. | UTF-8 throughout the terminal and toolkit, a scalable outline-font rasteriser with hinting and anti-aliasing, and fallback for missing glyphs. Test strings in Latin, Greek, Cyrillic, CJK and emoji render to the expected images, and the terminal handles combining characters and wide glyphs. |
| 600 | New | A GUI toolkit. | A widget library (buttons, lists, text fields, menus, layout, keyboard navigation) on `guicomp`. A settings app, the file manager and a text editor are built on it, and automated input scripts drive each one. |
| 601 | New | VirtIO sound and a mixing audio server. | A `virtio-snd` driver for QEMU, and `audiod` mixing several clients with resampling and per-stream volume. Two programs play at once without underruns for 10 minutes, and capture loops back correctly. |
| 602 | Upgrade | Better input and displays. | VirtIO tablet and multi-touch input with gestures, a virtio-gpu cursor plane, and two displays from EDID with hotplug. Pointer-driven test scripts pass, and a window moves between displays. |
| 603 | Upgrade | A useful web browser. | `ubrowse` gets a standards-based HTML5 tokenizer and tree builder, CSS selectors and box layout (block, inline and flex basics), PNG and JPEG images, and HTTPS through task 590. Twenty test pages render to golden images. |

## Batch 22 · Developer platform

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 604 | Upgrade | A complete C compiler. | `ucc` handles C11: structs, unions, floating point, variadic functions, `switch`, designated initialisers, with register allocation and basic optimisation. It compiles 30 OurOS user programs that pass their tests, and builds itself into a second-stage compiler with identical output. |
| 605 | Upgrade | Source-level debugging. | `udbg` reads DWARF line and frame tables, sets breakpoints by file and line, steps by source line, prints locals and backtraces, and uses hardware watchpoints. A scripted session on a sample program matches the expected transcript. |
| 606 | New | A sampling profiler. | `uprof` samples cycles through the PMU on QEMU `-cpu max` (timer fallback elsewhere), resolves user and kernel symbols, and writes flame graphs and Perfetto traces. On a program with a known hot loop the hot function holds at least 80 % of the samples. |
| 607 | Upgrade | Package management. | Versioned packages with dependency resolution, a signed repository index, delta updates and atomic rollback on top of the A/B state. Install, upgrade, a dependency conflict and a rollback each run against a local repository in QEMU. |
| 608 | New | WASI for WebAssembly. | `uwasm` implements WASI preview 1 (files, clocks, arguments, environment, random). Ten C programs compiled to `wasm32-wasi` on the host run unchanged, and sandbox rules confine them to their preopened directories. |
| 609 | Upgrade | A full Lua environment. | `ulua` gets the complete Lua 5.4 standard library and an `os` module for files, processes, sockets and event sets. The Lua test suite's portable subset passes, and two system tools are rewritten as Lua scripts. |

## Batch 23 · Virtualisation, containers and portability

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 610 | Upgrade | VirtIO devices for OurHV guests. | OurHV emulates VirtIO block, net and console for its guests, and runs guests with up to four vCPUs. An OurOS guest boots from its own disk, reaches the network and survives a checkpoint and restore. |
| 611 | New | Container images. | A layered image format on OurFS v7 snapshots and a `contain run IMAGE` command that combines namespaces, resource groups and the task-577 sandbox. Two containers from one image run isolated with per-container limits, and an image builds reproducibly from a recipe. |
| 612 | New | VirtIO vsock. | A `virtio-vsock` driver and `AF_VSOCK`-style sockets between guest and host. A host program and an OurOS service exchange 1 GiB, and the shell can be reached over vsock with no network configured. |
| 613 | Upgrade | RV64 on the shared core (finishes 557). | The RV64 layer implements the arch interface and its entry code saves the new frame. RV64 boots the shared process, syscall and VFS core, `scripts/test-cross-arch.py` passes on it, and the old RV64 runtime is deleted. |
| 614 | Upgrade | x86-64 on the shared core (finishes 558). | The same for x86-64. The last policy difference, refusing to restrict a process that has live threads, disappears, and the old x86-64 runtime is deleted. |
| 615 | New | Coverage-guided syscall fuzzing on three architectures. | A fuzzer generates syscall sequences from the ABI table and keeps inputs that reach new kernel coverage. It runs in CI on AArch64, RV64 and x86-64, replays every crash it has found, and closes 561's open conformance item. |

## Batch 24 · Reliability and quality

| ID | Type | Task | Acceptance |
| --- | --- | --- | --- |
| 616 | New | Kernel crash dumps. | On a panic the kernel writes its memory and CPU state to a dump area with a minimal writer that does not trust the crashed kernel's allocators, and `ucrash` opens the dump after reboot. Five seeded panics each give a usable dump with the panicking backtrace. |
| 617 | Upgrade | A tracing language. | The existing probe programs grow into a small language compiled to verified bytecode, with maps, histograms and stack keys, attachable to every tracepoint. Ten one-line scripts (syscall latency, top files, lock waits) give the expected results, and the verifier rejects twenty unsafe programs. |
| 618 | New | Coverage of the real kernel image. | An instrumented QEMU build records which kernel blocks ran and exports them at shutdown. CI merges the QEMU suites into one report, enforces a floor on the shared core, and raises the host floors by at least 5 points. |
| 619 | Upgrade | A weekly 12-hour soak. | A scheduled workflow runs `soak-smp-qemu.py` for 12 hours in chained jobs, on four and on eight CPUs, with a memory-growth trend check. It publishes a trend report, and any failure opens an issue with the console log. |
| 620 | New | Fault injection. | A seeded framework fails chosen allocations, block reads and writes, and network packets. Each filesystem, network and process path tested under injection fails cleanly with its documented error, with no leak, hang or panic, over 10,000 injected faults. |
| 621 | New | Performance regression tracking. | CI records the PERF, latency, throughput and boot-time results of each commit in a history file. A rise of more than 5 % against the median of the last 10 commits fails the run with the before and after numbers. |

## Suggested order

1. Batch 15 first: 562 unlocks 563, and 565–566 make the later batches safer.
2. Batch 16 (568–573) and Batch 17 (574–579) in parallel. 572 needs 571.
3. Batch 18 (580–585), then Batch 19 (586–591). 586 needs 587's per-CPU
   queues for its throughput target.
4. Batch 20 (592–597). 592 first, because it clears a standing CI failure.
5. Batch 21 (598–603) and Batch 22 (604–609) in parallel. 603 needs 590.
6. Batch 23: 613 and 614 as early as the kernel batches allow, so later
   kernel features reach all three architectures. 615 needs both.
7. Batch 24 can run alongside any batch. 620 and 621 pay off early.

## Progress

Tasks done: 40 of 60. Each entry says what changed, how it was tested, and
what is still open.

- **610 (2026-12-31), done.** OurHV can run a four-vCPU AArch64 guest with
  separate affinity, register, timer, GIC and FP/SIMD state for each vCPU.
  QEMU verified that three secondary host workers ran alongside the boot
  CPU, a nested OurOS kernel mounted its own disk, and its interactive
  console could bring all guest CPUs online and stop them. A second test
  exercised VirtIO block, console and NAT, saved a version 6 checkpoint,
  rebooted the host and restored four vCPUs with working guest SGIs, disk
  contents and networking. The standard two-vCPU suite passed as well.

- **602 (2027-01-01), done in QEMU.** The VirtIO GPU negotiates EDID support,
  validates the declared EDID blocks and reports every configured output
  with `gpu outputs`. `gpu display WIDTH HEIGHT OUTPUT` selects a single
  output; `gpu display 400 256 span` presents an 800×256 desktop through
  two separate scanout rectangles. Display events refresh the inventory
  and rebind restored heads. Sanitized host tests exercised wire encoding,
  padded, truncated and corrupt EDID, and bounds. QEMU checked both EDIDs,
  no-EDID fallback, invalid-output recovery, both scanout images, a VirtIO
  tablet resize and drag moving the focused terminal from head 0 to head 1,
  and release of GPU claims. The cursor now has a separate 64×64 resource
  on queue 1. QEMU checked UPDATE_CURSOR and MOVE_CURSOR completions,
  scanout-relative coordinates and hiding the cursor on the previous head
  during a crossing. A bounded protocol-B multitouch decoder keeps
  separate contact positions and tracking IDs. The desktop consumes taps,
  two-finger scrolling and pinch-to-scale gestures. Host tests exercised
  split reports, drag cancellation, scroll and both pinch directions.
  QEMU injected a tap, two-contact scroll and pinch through the VirtIO
  multitouch device and verified all three gesture counters and cursor
  teardown. The canvas also delivers signed scroll and zoom steps to
  OurGUI. The compositor routes them to the visible window under the
  gesture center. The document viewer handles both events, and QEMU
  verified that reversing each gesture restores the original pixels.
  `scripts/test-display-hotplug.py` disconnected and restored the second
  display three times through QEMU's D-Bus backend in WSL. During each
  disconnect, presentation stopped and the serial console stayed usable.
  Each reconnect restored EDID, presentation and the hardware cursor.
  GPU teardown returned all resource claims. Run this test with
  `dbus-run-session -- python3 scripts/test-display-hotplug.py` on Linux or
  WSL. The physical HDMI capture remains pending.

- **586 (2026-12-31), partial.** The AArch64 `tcpscale` profile expands the
  four-slot TCP table on demand to a ceiling of 1,024 stable slots, retaining
  the default profile for constrained systems. Allocation failure and link
  teardown preserve handle safety and release allocations. Stateful firewall
  tracking supports 2,048 flows; event sets hold 512 entries and a process
  can use all 64 system timers. The sanitized host TCP suite held 1,024
  connections and accepted 256 distinct streams; the firewall test checked
  1,024 established flows, and 50,000 sanitized TCP parser mutations passed.
  The QEMU scale test held 256 accepted connections (32 host-forwarded and
  224 loopback), 64 timers in the same event set, and 480 actual TCP slots;
  it checked each echo and returned to four slots after disconnect. The
  all-forwarded test reached 64 connections on Windows with no guest heap
  allocation failure. TCP now also negotiates timestamps on active and
  passive opens, echoes the recent timestamp, rejects stale or missing
  negotiated timestamps and samples RTT from echoed values. Sanitized tests
  covered serial wrap, the SACK option bound and 50,000 parser mutations;
  QEMU passed the 320-entry event set again with timestamp-enabled loopback.
  TCP receive now uses a tuple hash for IPv4, IPv6 and loopback, with stable
  slot indices for receive workers. The Windows QEMU Ethernet fixture held
  256 host TCP streams over VirtIO and 64 timers in the same event set,
  checked the payload on each stream and verified slot cleanup. The mixed
  forwarding and loopback case passed as well. The fourfold VirtIO bulk
  throughput target and larger wire segments remain open.

- **614 (2027-01-02), partial.** x86-64 now saves the shared exception frame,
  captures CR2 at trap entry and extracts syscall arguments through the
  architecture interface. The page accessibility operation walks the actual
  four-level page tables and checks user and write permissions at every level.
  Existing core-dump register ordering is preserved. The x86 QEMU suite,
  cross-architecture contract, architecture interface check, 20 four-CPU
  boots and 61,206 syscall fuzz inputs passed. x86-64 `waitpid` now keeps
  a child collectable when status copyout fails, handles nonblocking and
  namespace-local waits, and distinguishes signal termination from an
  ordinary exit. The four-CPU QEMU suite covers cancellation while blocked
  in `waitpid`. Shared VM code now builds and interprets user page-table
  entries through the architecture interface. Host tests verify the x86-64
  descriptor bits, including user access and the large-page flag. The shared
  builder now allocates a private PML4 and PDPT for x86-64, with its mmap slot
  clear of the kernel's storage and USB mappings. Both Multiboot and UEFI
  boot probes switch into the new tables, check access, write through the
  user mapping, and verify page reclamation. The shared TLB operations
  delegate to the LAPIC shootdown, which QEMU checks on secondary CPUs.
  The kernel context switch also runs 1,000 round trips on a separate
  stack during each boot probe. `arch_enter_user` now enters ring 3 from a
  shared frame, and its trap return resumes the original kernel caller.
  The boot probe checks RSP and FS-relative data through SYSCALL on the
  per-CPU and thread kernel stacks, then checks that a user exception uses
  the thread stack in the TSS. It also verifies restoration of the kernel
  FS base and trap stack.
  Applications still use the x86-64 process and syscall runtime, including
  its live-thread policy restriction.

- **568 (2027-01-02), done.** The shared file-descriptor layer now
  opens and reads existing sparse v7 files with 64-bit offsets. Raw and
  numbered seeks, process checkpoint restoration, and cached and direct
  reads preserve those offsets. The host fixture validates a checked v7
  file and exercises data, holes and EOF across the 4 GiB boundary. An
  AArch64 QEMU guest verified raw and numbered descriptors on a sparse
  file above that boundary. New AArch64 volumes formatted with
  `--wide-files` also support sparse writes through that boundary, up to
  8 GiB logical size. Host checks exercised 25 journal interruptions, shared
  extent isolation, scrub and reclamation. A four-CPU VirtIO QEMU guest
  wrote across 4 GiB and at the last byte of an 8 GiB sparse file, rebooted,
  and passed offline `fsck-v7`. Existing volumes upgrade offline with
  `recover-pi5.py upgrade-wide-files`: it checks a copy before and after
  setting the feature bits and changes only the feature word
  (`test-v7-offline.py`). On wide volumes a dense write reserves each fresh
  eight-block leaf as one contiguous run, and appends continue after the
  file's previous root. On a test volume with 12 one-block holes, 512 KiB
  written at once took 16 physical runs instead of 26, and 512 KiB of
  64 KiB appends took 16 instead of 22; a volume with only short holes
  still stores a dense leaf block by block (`ourfs_v7_scale_host.c`).
  The 4 GiB VirtIO QEMU run stopped abruptly after 2 GiB and 4 GiB of
  synchronized writes. It checked every word in the guest after reboot,
  matched all four per-GiB SHA-256 hashes on the host, and passed offline
  `fsck-v7`. The file had 1,048,576 data blocks in 156,049 physical runs.
  `scripts/test-v7-large.py` runs a 256 MiB case during regular verification
  and the 4 GiB case in the weekly workflow.

- **573 (2026-12-31), partial.** Compressed v7 volumes now have per-file
  compression policy inherited from directories. `datacompress` reports
  and updates the policy. Host tests verified inheritance, raw and compressed
  blocks, random offsets, at least 2:1 encoded size for repeated bytes,
  reboot and corruption handling. QEMU compared decoded bytes across
  restart, then recovered two abruptly stopped compressed workloads and
  passed offline `fsck-v7`. Physical allocation units still occupy 4 KiB;
  space-saving packed extents and the physical power-cut capture remain open.

- **600 (2026-12-31), partial.** The retained widget scene supports
  equal-sized horizontal and vertical box layout, forward and reverse
  focus traversal, keyboard menu selection and button activation. UFM
  uses layout and keyboard focus for its file rows. Sanitized host tests
  checked layout geometry, focus, menu navigation and activation. QEMU's
  OurGUI test verified Tab selects the next file row and Shift+Tab returns
  to the previous row through the VirtIO keyboard and canvas input path.
  Settings and editor ports and nested layout remain open.

- **603 (2026-12-31), partial.** UBROWSE uses the shared HTTP/TLS connector
  for numeric IPv4 and IPv6 addresses and DNS-resolved hosts. HTTPS accepts
  the installed system trust bundle and refreshes UTC for each connection.
  The QEMU PKIX suite verified the browser's accepted system-root connection
  and rejection of a wrong hostname, and passed the existing certificate
  validation cases. The HTML tree builder, CSS layout, image decoders and
  twenty-page rendering corpus remain open.

- **604 (2026-12-31), partial.** UCC supports member and array designators
  in local aggregate initializers, including reordered members, constant
  index expressions, nested braced initializers, and continuation after a
  designated index. QEMU ran the generated program and verified zero fill,
  repeated designations and the selected union member. The native-tools
  suite also passed its deterministic output and numeric-lexer rebuild
  checks. Full C11, a 30-program test matrix and a whole-compiler bootstrap
  remain open.

- **598 (2026-12-31), done in QEMU.** OurGUI has four workspaces with independent
  window visibility, hit testing and keyboard focus. Ctrl+G switches and
  Ctrl+T takes the focused window along. Layout files retain workspace
  assignments and older layouts open on workspace one. QEMU replayed the
  golden screenshot crops for window movement, workspace switching and focus,
  then verified resize and close. The compositor now polls input more often
  during a drag and uses a 60 Hz frame ceiling while the pointer is held.
  The scripted drag measured 37.5 FPS in the golden replay and the test
  enforces 30 FPS. Regenerate the crops with `scripts/test-qemu-devices.py`
  using `--only ourgui --image IMAGE --update-ourgui-goldens`. Physical HDMI
  verification with a keyboard and mouse remains pending.

- **599 (2026-12-31), partial.** The GUI terminal decodes UTF-8 across PTY
  reads, attaches combining marks to a base cell, reserves two columns for
  wide CJK and common emoji, and copies complete UTF-8 cells to the clipboard.
  Sanitized host tests covered split sequences, replacement handling, width,
  wrapping and backspace. QEMU built and opened the new terminal alongside
  the file manager. Outline fonts and screenshot coverage for all five
  scripts remain open.

- **569 (2026-12-31), partial.** OurFS v7 file mappings can take ownership
  of a clean page-cache frame. Alias references, private copy-on-write,
  EOF zeroing and shared dirty writeback still follow the VM's mapping
  rules. Sanitized host tests checked frame identity, allocation failure,
  COW and teardown. QEMU verified that 34 shared pages came from the cache
  and retained their data across restart. Four USB and two queued VirtIO
  abrupt stops during mapped updates and concurrent writes passed recovery
  and offline `fsck-v7`.
  Demand-paged ELF segments now look up authenticated bytes and the zero
  tail in the executable cache before allocating a frame. Host tests proved
  reuse when frame allocation is unavailable. QEMU passed the PIE and dynamic
  loader suites and the eight-instance ELF sharing test. Demand-paged PIE
  and dynamically loaded read-only ELF segments can now take a resident
  OurFS v7 page directly when its revision, bytes and zero tail match the
  authenticated image snapshot, without rereading storage. Host tests
  verified physical frame identity and rejected stale revisions, changed
  contents and nonzero padding. QEMU ran a PIE executable copied to `/data`
  using three storage cache frames, verified the dynamic loader and repeated
  the eight-instance sharing check. Legacy fixed-address executables still
  share the existing executable cache in their reserved physical pool.
  Direct storage backing for that legacy path remains open.

- **572 (2026-12-31), partial.** `ouros.root=v7` selects a checked OurFS v7
  root with explicit mountpoints. `/etc`, `/home`, `/sys` and `/var` are
  persistent. `/tmp` supports volatile files up to 1 MiB using kernel heap
  pages. The boot-selected INIT runs as PID 1 and adopts and collects
  orphaned processes from its namespace. QEMU verified persistence across
  a reboot, byte-identical `/tmp` streaming and its cleanup at reboot,
  fallback after superblock corruption, and real PID 1 adoption with the
  orphan's exit status. The legacy overlay and corrupt-marker checks,
  container PID namespaces, sanitized RAMFS tests, and Pi 5 header build
  passed. Sharing `/tmp` backing with the file page cache, the full
  userland matrix under the new root, and a physical Pi capture remain open.

- **571 (2026-12-31), partial.** RAMFS caches positive and negative path
  lookups for the complete caller identity, including supplementary groups.
  OurFS v7 caches metadata and negative lookups for a matching volume
  revision and effective UID/GID. Namespace mutations, permission changes,
  remount and repair invalidate the appropriate entries. The VFS resolver
  uses the cached RAMFS path for canonical absolute paths, and follows up
  to 40 symbolic links. Auxiliary mounts can cover existing local RAMFS
  directories, preserving their contents when unmounted; `isomountat`
  exposes this for ISO9660. Host tests exercised stale positive and negative
  entries, permission isolation, the 40/41-link boundary, busy mount
  references, and repeated allocation and teardown. Four pinned QEMU
  CPUs each completed 256 RAMFS and 24 V7 rename/unlink rounds, and the
  V7 filesystem check passed afterward. The 10,000-lookup QEMU comparison
  measured RAMFS positive/negative improvements of 9.3×/12.0× and V7
  improvements of 199.4×/175.0× above the syscall floor, with both FAT32
  cases also passing. ISO mounting outside `/mnt` passed the RAID fixture
  test. The RAMFS and owned-file host suites passed with ASan/UBSan, and
  all 12 parser targets passed 10,000 sanitized mutations each. Process
  working directories retain their mount across exec and get an independent
  reference on fork. The monitor and services prevent a mount from hiding
  or invalidating a live working directory. QEMU checked busy ISO mounts,
  service teardown, INIT and container lifecycle. A single vnode table,
  broader mount targets and caches for other filesystem backends remain open.

- **613 (2027-01-02), partial.** The RV64 supervisor vector now saves
  the shared architecture frame, including x0, sepc, sstatus, scause
  and stval. Its C trap handlers consume that frame directly, including
  the fork, syscall replay and fault-report paths. Compile-time layout
  checks bind the assembly offsets to the C structure. RV64 also has
  a procedure-call kernel context switch, a real SATP snapshot and
  IRQ save/restore through the shared interface. The QEMU boot
  self-test exercises 1,000 context switches and nested IRQ masking.
  The active Sv39 root is now used to check user data permissions
  before byte and word copies. The two-hart user fixture exercises
  writable stack copies, read-only code rejection, invalid ranges,
  and restoration of supervisor interrupt and SUM state.
  The shared process and scheduler code now interprets saved IRQ state
  through the architecture interface on all targets. The shared VM also
  uses architecture-specific page-table encodings. Host tests verify Sv39
  physical page numbers, writable and executable bits, and access tracking.
  AArch64 QEMU verified huge-page allocation and splitting after the change.
  The RV64 boot fixture now constructs its private Sv39 tables using the
  same checked builder as AArch64. It audits user and supervisor mappings
  and switches between kernel and user roots through the shared MMU
  interface before entering user mode. The RV64 mmap window also avoids
  the identity-mapped RAM slot. Application entry now uses `arch_enter_user`
  through both kernel-stack paths, with the user stack and thread pointer
  stored in the active trap frame. The boot fixture also changes a live
  mapping and checks that local and SBI remote fences update both harts.
  The live page-table walk captures the level and permissions that
  distinguish a missing page from a denied user access in a trap.
  RV64 now saves FP state in the shared process format. The QEMU fixture
  verifies that first use clears the register file and control state, and
  that an unrelated illegal instruction takes the ordinary fault path.
  `scripts/build-riscv64.ps1 -SharedCore -Test` builds a separate image and
  boots the shared process, syscall and VFS core with one SBI user worker
  when a second hart is available. The worker has its own timer and saves
  user stack, thread pointer and FP context before returning to the broker. QEMU
  checks the shell, exec, user pointers, fork and `waitpid`, pipelines, and
  storage persistence across two boots of that image. Its shared network
  worker services VirtIO-net PLIC interrupts with guarded kernel stacks.
  QEMU verifies wire ARP, ICMP and UDP, and TCP loopback with numbered
  readiness and half-close. The shared ELF layout also accommodates the
  RV64 SDK's large static images. The existing TCP wire and HTTP/TLS suite
  verifies echo, refused connections, response bodies and certificate
  hostname rejection. The SDK's interpreter-free PIEs use the same
  dependency loader as interpreted executables. QEMU verifies static
  relocations, rejection of an unmapped relocation, read-only library text,
  and separate writable state in the two library clients. The matrix checks
  byte parity in a 48 KiB pipeline, early pipe closure, and dispatch on the
  second hart. `scripts/test-syscall-fuzz.py --riscv-shared` replays the
  regression corpus and checks the shared RV64 dispatcher against the
  AArch64 conformance values. The shared build exposes `/dev/ourhv` through
  the common descriptor and VFS paths. Its checkpoint test saves a four-hart
  guest to OurFS v7, restores guest memory and VirtIO state after reboot,
  rejects a corrupted checkpoint, and verifies the volume offline. The
  shared core now backs anonymous shared mappings with the existing shared
  memory object. The RV64 fixture checks a page first touched after fork,
  private copy-on-write, PI mutexes, and a futex timeout. Platform reports,
  library rejection, and OurFS v7 journal recovery, descriptor writes and
  read-only restart are covered on the shared image. The kernel-memory CI
  job uses that image for the matrix and syscall conformance. The default
  image cutover and old runtime removal remain open. The shared RV64 pipeline
  now writes v7 redirection into an unnamed inode and publishes it only when
  every stage succeeds. A failed or timed-out stage leaves the original file
  intact. A staged append also refuses publication if another transaction
  changed the volume before publication.
  The RV64 build
  and its one- and two-hart QEMU boot,
  runtime, library, Wasm and filesystem suites passed. The shared
  shell, exec, pointer containment, fork, pipeline and persistence
  matrix passed on all three architectures. The architecture interface
  check, AArch64 tickless and fair scheduling, and Pi 5 header build
  also passed. RV64 replayed ten syscall regression inputs and matched
  all 25 existing conformance verdicts, then ran 16,841 fuzz inputs
  without timeouts or child faults. The RV64 runtime now implements
  `waitpid` for a named child or any child, including `WNOHANG` and
  encoded exit and fault status. Invalid result addresses leave the
  child available for collection. QEMU exercised those cases and
  verified that `WNOHANG` returns while a child's file-lock wait is
  pending, and that a normal wait collects it after the lock timeout.
  The remaining conformance differences and shared-core migration
  are still open.

- **581 (2026-12-30), done on AArch64 QEMU.** A single eligible fair task on the boot
  CPU uses an absolute deadline instead of the periodic timer. The
  scheduler accounts elapsed counter ticks and merges execution deadlines
  with a one-second checkpoint. An interrupt-driven UART wakes a running
  task or an idle shell. QEMU with one and four CPUs measured five to eight
  boot timer interrupts over a five-second spin and verified that charged
  CPU time matched elapsed time within 100 ms. The single-CPU baseline
  took 522 interrupts including command overhead. The kernel scheduling
  CI group runs both configurations. A task pinned to CPU 1 took ten local
  timer interrupts over five seconds. The boot CPU waited for the worker's
  completion event, and a UART interrupt cut the worker slice promptly
  on cancellation. An established, idle VirtIO TCP
  session used 2.78 timer interrupts per second versus 100.23 in polling
  mode, with correct echo and close after the idle period. The network
  CI group exercises both paths. Active protocol work that needs polling
  keeps its existing service interval. All 71 native host suites passed,
  along with the three-architecture shell and persistence matrix and
  Pi 5 and Zero 2 W kernel builds. Physical Pi validation remains open.

- **580 (2026-12-30), done on AArch64 QEMU.** The shell, desktop,
  user-space init and headless server startup paths share automatic CPU
  and interrupt bring-up. Startup jobs run after the workers are ready.
  The serial monitor gives runnable supervised services a bounded worker
  round and resumes polling the console afterward. The startup policy
  honors `ouros.smp=off`. Pi builds require `ouros.smp=on` for automatic
  bring-up pending physical qualification.
  The local QEMU serial shortcut changes the CPU set between scheduler
  rounds and requeues eligible work. Offlining refuses to strand a task
  or drop an active deadline reservation. A single EL0 thread passed
  100 live offline and online cycles while its shell stayed open. The
  test also checked refusal with one allowed CPU, an init child on CPU 2,
  and real TCP echo plus a supervised worker probe in the server profile.
  The diagnostic hotplug and lifecycle suites each passed 100 cycles.
  A later Windows QEMU run hit the known missing SGI setup reply during
  live re-online. Re-signalling the existing route request inside its
  original timeout passed both 100-cycle hotplug checks, then passed a
  second 100-cycle live run.
  The startup regression passed with four CPUs, an opt-out and two CPUs,
  with equal page counts after shell exit. The four-CPU scheduler checks
  and one mixed SMP soak iteration passed. Pi 5 header and Zero 2 W
  kernels built, and physical boot and hotplug are pending.

- **587 (2026-12-30), partial.** Multicore socket calls passed local verification.
  Raw TCP connect, accept, status, read, write, shutdown and close, and UDP
  open, nonblocking receive, send and close can run in user slices. A
  per-protocol admission lock protects table lifetimes and token-striped
  locks serialize aliases while allowing independent data calls. Numbered
  socket data calls share those guards. Blocking waits, thread-owned raw
  calls, descriptor installation and other policy-sensitive operations
  retain the broker path. Connect events are reported to the security
  monitor at the round boundary before further syscalls. VirtIO-net can have
  up to eight transmit descriptors outstanding and validates completion
  identity before reclaiming a slot. The QEMU user-network backend reports
  one offered hardware pair even with `mq=on`.
  The four-stream fixture pins one echo server to each CPU. With the same
  four streams on one CPU it measured 521 KiB/s, and 694 KiB/s on four CPUs
  (1.33x). All 1 MiB of echoed data matched. The 6,123 local data calls were
  distributed 1,531/1,530/1,531/1,531 across CPUs 0–3, with zero brokered
  data calls. TCP connect and UDP echo also passed on the debug kernel;
  worker I/O lock checks and the broker fork-storm regression passed.
  The original IRQ, packet-capture, IPv4/IPv6-only and 14-case PKIX
  regressions passed on the refreshed local fixture. The signed deployment,
  listener rollout, admission quota and HTTP/SSH fairness tests also passed.
  Host OpenSSL interoperability and the complete TLS 1.3 QEMU suite passed,
  including session resumption, HTTPS range resume, trust persistence,
  DNS fallback, firewall enforcement and fragment reassembly.
  The single-pair VirtIO backend now groups established IPv4 TCP segments
  by connection and processes independent queues across available CPUs.
  Ingress policy stays ordered, each connection receives its frames in FIFO
  order, and each receiving lane validates its transport checksums before
  touching socket state. Control and trace processing stays on the boot
  CPU. RX buffers return to the device after the batch joins. TCP transmit
  batches publish up to one ring of descriptors per device notification.
  Ordered TCP data also uses bulk copies across the receive ring, with the
  existing reassembly logic handling out-of-order bytes.
  `--socket-smp` checks distinct echoed streams, receive work on all four
  CPUs, and at least 99% local raw data calls. A bounded lock wait may fall
  back to the broker when the host deschedules the CPU holding the lock.
  `--require-scaling` separately enforces the 2.5x throughput target.
  The Clang QEMU build echoed 1 MiB with all four CPUs processing both
  socket calls and TCP receive work. It logged 370 parallel receive
  batches, 5,124 local data calls and 9 broker fallbacks, with zero TCP
  retransmissions. Aggregate throughput was 647 KiB/s on four CPUs and
  379 KiB/s on one CPU (1.71x). The GCC QEMU build echoed the same 1 MiB
  at 708 versus 496 KiB/s (1.43x), with 372 parallel batches, 5,122 local
  data calls, 13 broker fallbacks and zero TCP retransmissions. The
  scaling goal, numbered socket lifecycle and hardware multiqueue remain
  open. Retesting with the deadline-driven network worker yielded 3,244
  versus 1,618 KiB/s (2.00x), with 5,429 local data calls and no broker
  fallbacks or retransmissions.

- **570 (2026-12-30): done; host and QEMU verified locally, CI pending.**
  VirtIO block and QEMU NVMe attach a queue shared by copies of their block
  device. FAT32, OurFS v7 and swap use the existing block entry points, which
  submit cache misses, staged writes and flushes through that queue. Journal
  publication uses a flush followed by a FUA write. Overlapping reads and
  writes retain submission order. The VirtIO transport supports up to eight
  sectors per request, and both QEMU transports wait on completion interrupts
  when the boot CPU can receive them, with polling for masked or unrouted
  callers. Host crash replay covered 4,745 queued images and 38 durable log
  publications. QEMU verified the 4 MiB file and NVMe FAT32 file after an
  abrupt stop, observed 8,565 VirtIO and 673 NVMe interrupts, and counted 129
  successful VirtIO FUA writes. The loaded latency tests passed under the
  existing budgets (p95 40.705 ms initially, 42.735 ms after suppressing
  device interrupts on the masked polling path). With the test restricted to
  four host CPUs, loaded p95 was 32.123 ms on the prior kernel and 35.717 ms
  with the queue. Both passed the existing 50 ms p95 budget.
  Rebuilding the exact pre-change revision `2ecb4dc` from a source archive
  and running the same app on both kernels measured sequential 4 MiB
  write/read times of 1,474/1,235 ms before and 1,204/1,213 ms after;
  64 random 4 KiB write/read times were 532/272 ms before and 384/243 ms
  after. A second paired run measured 1,080/1,109 ms before and
  1,246/1,196 ms after, with random times of 446/276 ms before and
  375/226 ms after. These are local QEMU measurements with the same fixture
  and app. The separate NVMe v7 benchmark compares direct polling and queued
  interrupts in the same kernel, using a disposable 32 MiB fixture. Its full
  run measured 5,669/781 ms and 6,498/982 ms for sequential writes and reads,
  and 410/88 ms and 369/55 ms for random writes and reads, respectively.
  Both NVMe modes preserved the expected file after an abrupt stop. The
  queue recorded 88,079 interrupts, with zero in direct mode.
  Masked callers suppress VirtIO interrupts and poll the used ring; other
  callers arm interrupts before notification to avoid a lost sleep wakeup.
  The VirtIO swap test moved a 384 MiB working set through a 256 MiB guest
  in 274 s, verified 86,959 page-outs and 47,616 page-ins with no errors,
  and completed 2,194,392 queue requests. It joins the USB swap test in the
  kernel-memory CI group. The host queue has 100% line coverage; its ASan
  and UBSan suite, queued crash replay, 71 native suites and the four-cut
  concurrent v7 workload all passed.
  The SMP broker now copies and queues descriptor writes on queued v7
  storage with a pinned open file description. The next scheduling round
  runs one write on the boot lane while worker CPUs run user code and
  non-filesystem fast paths. The journal keeps one owner until completion, and the syscall
  returns its result only after the transaction finishes. Signal cancellation
  releases pending work and its pin. Shared mappings keep their quiescence
  requirements. The four-host-CPU hosted-profile checks measured loaded p95
  of 14.742 and 14.422 ms against the earlier 35.717 ms and the existing 50 ms
  budget. Both runs completed all 33 queued writes, and 19 and 17 writes
  overlapped worker execution. The final shared-mapping guard run measured
  16.155 ms p95, with 27 of 33 writes overlapping worker execution. The QEMU
  cut workload covered positioned and numbered
  writes and independently verified recovery after four cuts. Worker I/O
  cleanup and the broker fork-storm suite passed. Physical Pi USB/SD
  fallback verification remains open.

- **601 (2026-12-28): done; QEMU verified locally, CI pending.**
  `drivers/audio/virtio_snd.c` drives QEMU's virtio-sound-device: PCM info,
  48 kHz stereo S16 parameters, prepare/start/stop/release, and four
  2,044-frame periods in flight per direction (170 ms) through
  `virtio_mmio_submit_chain`. `audio select virtio` puts `/dev/audio` and the
  existing `audiod` mixer (four clients, resampling, per-stream volume) on
  it. `test-virtio-snd-qemu.py` (CI userland group, 20 s) mixes two
  resampled clients into QEMU's WAV output. It checks both tones at their
  45/35 volume ratio and no underrun gap, and capture at about 48 kHz on the
  `none` backend. Locally it also ran 10 minutes as 3 × 210 s: no silent
  run over 1 frame, ratio 1.29, late=0. That needed `audiod` to stay up to
  64 ms ahead of its clock and RT-class clients. Open: true
  capture loopback, because QEMU's WAV backend cannot record; jacks and
  channel maps; the event queue; Pi audio.

- **588 (2026-12-28): done for QEMU; QEMU verified locally, CI pending.**
  `qnet linklocal` takes an RFC 3927 IPv4 link-local address, so the link
  comes up without DHCPv4 and IPv6-only networks work. The neighbor cache
  is RFC 4861: INCOMPLETE retries, REACHABLE, STALE, DELAY, unicast PROBE
  and deletion. `UOS_IPV6_TCP_LISTEN_DUAL` is a dual-stack listener
  (`tcpsrv echo46`). `httpget dns:[IPV6]:PORT` resolves through IPv6
  resolvers. Tests: the `net-protocols` host suite (NUD sequence and the
  dual listener) and `test-ipv6-qemu.py` (CI network group), which runs
  TCP, UDP, DNS and HTTP on QEMU's IPv6-only and IPv4-only user networks.
  The existing SLAAC/DHCPv6 and dual-stack HTTPS QEMU suites pass. TCP
  stays within the 1,280-byte minimum MTU, so its path MTU is fixed; UDP
  honors Packet Too Big. Open: the Pi's Ethernet keeps its own IPv6 path,
  which needs a Pi; automatic link-local fallback when DHCPv4 fails;
  resolvers learned from RAs are reported but not used by default; uhttpd
  still listens on IPv4 only.

- **590 (2026-12-28): done except a public root bundle; QEMU verified
  locally, CI pending.** `lib/sigverify.c` adds ECDSA P-384, Ed25519 and RSA
  PKCS#1/PSS with SHA-384 and SHA-512. `x509_verify_path` does RFC 5280
  validation (CA flags, path length, key usage, purpose, unknown critical
  extensions, dNSName name constraints) and checks locally supplied CRLs.
  TLS 1.3 gains client certificates in both directions (`HTTPGET_CRL`,
  `HTTPGET_IDENTITY`, `TCPSRV_CLIENTS`). Tests: `test-x509-path.ps1` (host
  suite, 26 verdicts); client certificates against Python's OpenSSL in
  `test-tls13-stream.ps1`; an appended x509 fuzz target; and
  `test-pkix-qemu.py` (CI network group). In QEMU, httpget accepts a real
  OpenSSL chain for four CertificateVerify schemes, and refuses revoked,
  misissued, wrong-host and expired chains. Client certificates are
  checked both ways. Open: the trust store holds four anchors, so no public
  root bundle ships; OCSP and CRL fetching; policy processing; non-DNS name
  constraints; server identities other than P-256.

- **595 (2026-12-27): done; QEMU verified locally, CI pending.**
  `attest provision` creates a P-256 device key under `/data/.attest` and
  prints its public key for out-of-band enrollment. `attest quote` and
  uhttpd's `GET /attest/NONCE` return a document with the nonce-bound
  quote, the measurement log and an ECDSA signature made through the
  kernel keyring. `scripts/attest-verify.py` checks the signature, nonce,
  chain and a known-good policy in pure Python. `test-attest-qemu.py` (CI
  network group) accepts a known-good boot and a reboot, and refuses a
  replayed document, an edited log, an unexpected program, changed boot
  arguments, a changed kernel and a re-provisioned key. Open: no hardware
  root of trust; the key file is readable by local programs on volumes
  without file modes (OurFS v5); documents are refused once the boot
  events leave the 64-event log; the DTB digest is not compared because
  firmware writes a fresh rng-seed into it (measuring it without that
  property would close this); not run on a Pi.

- **605 (2026-12-27): done; QEMU verified locally, CI pending.**
  `user/runtime/dwarf.c` reads DWARF 2-5 line tables, `.debug_frame` CFI and
  `.debug_info` functions, parameters, block locals and types. `udbg` gains
  `break FILE:LINE|FUNCTION`, `next` over calls, CFI backtraces, typed
  `locals` and `print`, and `watch NAME`; a kernel bug that dropped a
  watchpoint at every breakpoint or step stop is fixed. `DBGDEMO.ELF` (app
  186) keeps its DWARF. `test-udbg-qemu.py` (CI kernel-sched group) matches
  a 25-command transcript; the `dwarf` host suite checks against an Arm GCC
  fixture and 3,000 corrupted copies. Open: optimized code (location
  lists), `.eh_frame`, floats and arrays, `finish` and frame selection.

- **582 (2026-12-27): done except the 90 % busy floor; QEMU verified
  locally, CI pending.** Multicore rounds give fair tasks equal 20 ms
  slices, take the lowest virtual runtime across CPUs (`fair_global`), cut
  a round 250 us after a CPU hands a call to the broker, count sleeps from
  the call, and unpin only the ASIDs a round pinned (it cleared a 4 KiB
  array every round). `/proc/cpuidle` reports per-CPU busy time.
  `test-fair-smp-qemu.py` (CI kernel-sched group): weights 1-4 on four CPUs
  within 1 % of their shares; eight interactive processes wake within 2 ms
  at p99 beside eight CPU-bound ones (540 us, under `-icount`, since the
  Windows host's timer resolution distorts real-time QEMU timers). Open:
  every CPU stays only 80 to 93 % busy under that load (55 to 78 % before), not
  reliably above 90 %, because a round is a barrier and the workers idle
  while the broker works; the check fails below 75 %. Lifting it needs lanes refilled
  without waiting for the whole round (syscalls on any CPU, task 587).

- **615 (2026-12-27): done; QEMU verified locally, CI pending.** `sysfuzz`
  (app 185) generates syscall sequences from the ABI's IDs with typed
  arguments and results feeding later calls, runs each in a forked,
  unprivileged, unveiled child, prints it first, and keeps inputs that
  raise `/proc/kcov`'s block count on a `-KernelCoverage` kernel.
  `test-syscall-fuzz.py` (CI kernel-memory group) replays
  `tests/fuzz/syscall/regressions.txt` and the 25-input conformance set on
  AArch64, RV64 and x86-64 (10 agree; 15 recorded per architecture, the
  RV64 and x86-64 runtimes' differences), then fuzzes each for 45 s,
  AArch64 guided. This closes 561's open conformance and RV64/x86-64
  fuzzing item. No kernel crash found yet, so the regressions file holds
  ten kept corpus entries. Open: RV64 and x86-64 are unguided; spawn,
  fork, exec and sleeps are not fuzzed; x86-64 has no WNOHANG, so a
  blocking input there waits without a timeout.

- **618 (2026-12-27): done; QEMU verified locally, CI pending.**
  `build.ps1 -KernelCoverage` instruments the kernel's own code with
  `trace-pc` into a bitmap in the retained RAM section (`kernel/core/kcov.c`,
  `kcov` command). `scripts/kcov/sitecustomize.py` gives any test's AArch64
  QEMU a QMP socket and `-no-shutdown` and saves the map periodically, at
  kill and at guest power-off; `scripts/kernel-coverage.py` maps call sites
  to sources through the linker map and holds the shared core to
  `docs/kernel-coverage-floor.json`. `test-kernel-coverage.py` (CI
  kernel-memory group) runs nine process, syscall and scheduler suites:
  shared core 39.5% of 12,501 blocks, floor 37. Host floors: the `ramfs`,
  `memory` and seven more existing suites are now measured, new ramfs tests
  cover links, pins, patches and symlinks (64.8% to 97.5%), total floor 80
  to 88. Open: `lib/` and `reset.c` are not instrumented; RV64 and x86-64
  have no coverage build; only nine suites feed the report.

- **589 (2026-12-27): done; QEMU verified locally, CI pending.** `utun
  wg-dial` and `wg-listen` carry the TUN routes as WireGuard: the
  Noise_IKpsk2 handshake with X25519, ChaCha20-Poly1305 and the new BLAKE2s,
  transport messages padded to 16 bytes, a 2,048-counter replay window, and
  a rekey every `UTUN_REKEY` seconds (`lib/wireguard.c`). IPv4 sockets gain
  `UOS_UDP_LARGE` (1,452 bytes) so one message fits one datagram.
  `tests/wireguard_host.c`: the RFC 7693, 7748 and 8439 vectors and every
  handshake and transport byte against `scripts/wireguard-reference.py`, an
  independent Python implementation (WireGuard publishes no handshake
  vectors). `test-distributed-qemu.py --only wireguard`: two TCP echoes of
  16 KiB across a rekey, no clear TCP, every initiation decrypted by the
  reference. Open: no cookie replies under load, roaming, multiple peers or
  key expiry without rekey; Pi Ethernet and the RISC-V and x86-64 drivers
  carry only small datagrams, so large sends there fail with `UOS_EMSGSIZE`.

- **611 (2026-12-27): done; QEMU verified locally, CI pending.** `cimage`
  (app 183) builds images from recipes: content-addressed layers, a
  manifest whose ID is a SHA-256 over layers and settings, and a merged
  root on an OurFS v7 snapshot; `FROM` shares layers. `contain run`
  snapshots the root per container and combines PID, mount and network
  namespaces, a resource group and the task-577 pledge and unveil. `cbox`
  (app 184) reports from inside. `test-container-qemu.py`: same ID on
  rebuild and from a host-side computation, layer reuse, two concurrent
  containers isolated with limits 128 and 384, a hog stopped under 96
  pages. Open: one file per layer, no image export or garbage collection
  of unused layers, containers are not removed automatically; the
  non-CI `Containers` shell mode fails its disk-readback check on both
  images, also without these changes.
- **579 (2026-12-27): done; QEMU verified locally, CI pending.** A stopped
  job's writable memory, registers, FP state, signal state, open files,
  pipes held at both ends and timers are saved by the shell's `checkpoint
  PID FILE` (`UOS_SYS_CHILD_CORE` with `UOS_CHILD_CHECKPOINT`) and run again
  by `restore FILE` (`UOS_SPAWN_RESTORE`). Restore reloads the unchanged
  image through the normal loader, rebuilds the frame with the new
  `arch_frame_restore_user`, validates addresses and the heap, and uses the
  restorer's identity and limits. `ckcount` (app 182);
  `test-checkpoint-qemu.py`: saved at 1000 (7 pages, 34 KB), a socket
  holder, a stranger and a damaged file refused, restored after a reboot,
  resumed with memory, pipe, timer and file intact, counted to 2000.
  Open: PIE programs, threads, children, sockets, pipe contents and file
  mappings are refused rather than saved; pending timer expirations are
  not kept; restore is AArch64-tested only.
- **607 (2026-12-27): done; QEMU verified locally, CI pending.** The
  package manager already had versioned releases, exact-version
  dependency resolution with conflict and cycle checks, signed catalogs
  and indexes, crash-atomic installs and rollback. New: v3 catalogs carry
  members as deltas (lib/package_delta.c) against the installed base,
  rebuilt and verified at staging, built by `build-repository.py`.
  `test-package-delta.py`: install 1, delta upgrade to 2 (454-byte catalog
  instead of 8,377) whose rebuilt ELF runs, delta refused without its
  base, a dependency conflict refused, rollback to 1; the lifecycle test
  still passes. Open: deltas need the exact installed base (no chains),
  and dependencies remain exact versions rather than ranges.
- **597 (2026-12-27): done; QEMU verified locally, CI pending.** New
  flight tracepoints (exec, file, priv, net) and hooks on process
  creation, sandbox denials, logins and debugger calls feed twelve rules
  (lib/secmon.c); alerts become `alert` audit records and `secmon`
  counters. `secatk` (app 181) runs twelve attacks; `test-secmon-qemu.py`:
  ordinary work raises none, each attack raises its alert once, the audit
  log holds 12 alert records and verifies; `tests/secmon_host.c` adds
  2,000 rounds of benign events; the kernel soak now fails on any alert.
  Open: rules are built in, not loadable; a busy rules engine on another
  CPU drops the event (counted); no Pi run.
- **574 (2026-12-27): done; QEMU verified locally, CI pending.** Processes
  gain a process group and session (0 meaning the VT's session), set with
  new `UOS_SYS_TERMINAL` operations behind `setsid`, `setpgid`, `getpgid`,
  `getsid`, `tcsetpgrp` and `tcgetpgrp`, plus `UOS_TERMINAL_JOB_INFO`.
  The shell gives each job its own group and the foreground job the
  terminal; a background reader gets SIGTTIN (29), which stops its group
  and restarts the read on continue, returns `EINTR` to a handler, or
  `EIO` when ignored. `ps -j` and `top` show groups, sessions, limits and
  CPU times; new error `UOS_EIO` appended to the ABI table. `jobchk` (app
  180); `test-jobctl-qemu.py`: 14 cases, a stopped background reader,
  `jobs`, `ps -j`, `fg` with typed input, `top`. Open: SIGTTOU is not
  raised; `kill` cannot address a group; IDs are global PIDs even inside
  PID namespaces; the non-CI ShellJobs mode still expects a message the
  shell dropped in 8603feb.
- **578 (2026-12-27): done; QEMU verified locally, CI pending.** Shared
  memory objects behind numbered descriptors (`UOS_NFD_SHM_OPEN`,
  `SHM_UNLINK`, `MEMFD`, `SHM_TRUNCATE`; libc `shm_open`, `shm_unlink`,
  `memfd_create`, `ftruncate`, `fstat`, and `MAP_SHARED | MAP_ANONYMOUS`)
  whose pages every shared mapping uses directly. Kernel PI mutexes work
  in shared memory and stay "died" for the next locker, which gives
  robust and process-shared pthread mutexes; condition variables already
  key futex words by object. `shmchk` (app 179); `test-shm-qemu.py`: 18
  cases, then 1 GiB through a 1 MiB ring between two processes in 2.2 s
  with 12,511 futex calls; the user VM host test covers the object.
  Open: 64 MiB per object and 32 names; robust mutexes owned by a thread
  that exits inside one process are not sticky (only shared ones are).
- **577 (2026-12-27): done; QEMU verified locally, CI pending.**
  Processes gain an unveil list (`UOS_POLICY_UNVEIL`, rights r/w/c/x,
  locked for children, checked on resolved paths) and an exec-time syscall
  filter (`UOS_POLICY_FILTER_EXEC`); `uos_pledge` maps twelve promise
  groups onto that filter and the permission bits. `sandbox` (app 177)
  imposes both; `escchk` (app 178) attempts the escapes. Refusals are
  audited as `unveil` and `syscall-filter`. `test-sandbox-qemu.py`:
  unsandboxed 19 filesystem reaches succeed; sandboxed, work inside
  `/tmp` succeeds and 24 escapes (paths, `..`, links, descriptors,
  spawn/fork/exec, UDP, TCP, ports, env, unveil after lock) return
  EACCES; the audit chain verifies. Open: promise groups are coarse
  (cpath without wpath keeps the file-write permission, so opening for
  write is still allowed inside unveiled `w` paths); no Pi run.
- **583 (2026-12-27): done; QEMU verified locally, CI pending.** Groups
  gain `cpu.weight`, `memory.high`, `pids.max` and `io.weight` beside the
  existing `memory.max` and CPU quota, read and set through
  `UOS_CGROUP_SET`/`GET` and run by `cgctl` (app 176).
  `test-cgroup-qemu.py`: pids.max 4 let 2 of 8 forks through (EAGAIN for
  6), memory.max 400 pages stopped a process at 1280 KiB, memory.high 200
  counted 32 events while the allocation completed, invalid controls were
  refused, cpu.weight 300:100 gave 2.36x the CPU on one CPU, io.weight
  400:100 gave 2.13x the fsyncs, and GOVCHK's group cases still pass.
  Open: weights are relative, not exact (fair-class catch-up and
  one-request writers); memory.high reclaims only with swap on; io.weight
  orders fsync writeback, not the block queue.
- **575 (2026-12-27): done; QEMU verified locally, CI pending.** The
  POSIX thread runtime gains attributes, error-checking and recursive
  mutexes, timed condition waits on either clock, read-write try locks,
  barriers, spin locks, 64 thread-specific keys with destructors,
  `pthread_exit`, cleanup handlers and deferred cancellation (condition
  waits poll in 50 ms slices so a cancel is seen). A lone thread's timed
  wait now sleeps instead of failing, since the kernel refuses futex
  waits in a single-threaded process. `PTHCHK.ELF` (app 175) passes 28
  cases on four CPUs and an 8-thread malloc, snprintf, sscanf and printf
  hammer whose 160 printed lines all arrive whole; POSIXCHK threads and
  THRCHK's 64-thread condition stress still pass (`test-pthchk-qemu.py`).
  Open: asynchronous cancellation; per-thread stack sizes (fixed 16 KiB);
  process-shared mutexes are task 578.
- **608 (2026-12-27): done; QEMU verified locally, CI pending.**
  `uwasm --wasi` implements WASI preview 1 (`user/runtime/wasi_host.c`):
  arguments, environment, realtime and monotonic clocks, `poll_oneoff`
  sleeps, `random_get`, `proc_exit`, and files and directories through a
  descriptor table, confined to `--dir GUEST:HOST` preopens (absolute
  paths and `..` return `ENOTCAPABLE`). Ten C programs in `tests/wasi/`,
  compiled on the host with Clang for `wasm32-wasip1`, run unchanged
  (`test-wasi-qemu.py`): output, arguments, environment, a 30 ms sleep and
  UTC, random bytes, file I/O with seek and stat, a directory with
  readdir, rename and removal, six refused escapes, exit status 42, and a
  sieve plus recursion; without a preopen the file program reaches no
  directory. The existing Wasm and JIT cases still pass. Open: no
  wasi-libc (the programs use a small shim header, so libc-level calls
  such as `printf` are not exercised); sockets and `fd_pread`/`fd_pwrite`
  are not implemented; file timestamps are zero.
- **617 (2026-12-27): done; QEMU verified locally, CI pending.** `trace
  run KIND [if FIELD OP N] count|sum FIELD|hist FIELD [by FIELD]` compiles
  in the kernel (`lib/trace_script.c`) to probe bytecode that the existing
  verifier checks; the VM gained comparisons and map instructions (per-key
  count, sum and log2 histogram, 32 keys per CPU). Scripts attach to any
  of the eight flight tracepoints, recording or not, with `caller` as a
  stack key named by kernel symbols. Ten scripts gave the expected results
  (`test-trace-script-qemu.py`): 100 forks in a fork storm, a 25 ms sleep
  in bucket 21, 120 timer interrupts, `exception_dispatch+0xec` as the
  syscall call site, 857 contended waits on the SMP queue lock; the host
  test rejects twenty unsafe programs. The ticket-lock path now traces
  contended acquisitions too. Found and fixed on the way: RCU kept four
  reader slots while eight CPUs used them (`fix(rcu)`). Open: no
  file-level tracepoint, so "top files" is not one of the ten; one script
  at a time.
- **576 (2026-12-26): done; QEMU verified locally, CI pending.**
  `SA_SIGINFO` handlers get a `siginfo_t` with the sender's PID and UID,
  the code (`SI_USER`, `SI_QUEUE`, `SI_TIMER`, `SEGV_MAPERR`,
  `CLD_STOPPED`), the SIGSEGV fault address and the queued value.
  `SIGRTMIN`..`SIGRTMAX` (21–27) queue up to 32 instances, lowest number
  first and in sending order within one, through `sigqueue` (a magic word
  on `UOS_SYS_SIGNAL_SEND`, so no new syscall ID); their default ends the
  process. `uos_signal_take` reads a pending signal of a mask with its
  siginfo, and an event-set `UOS_EVENT_SIGNAL` entry whose object is that
  mask becomes readable while one is pending. `SIGCHK.ELF` (app 174) passes
  40 cases, and POSIXCHK's signal and event-set cases still pass
  (`test-sigchk-qemu.py`). Open: real-time numbers are 21–27, not Linux's
  32 and above, because signal masks are 32 bits; no `ucontext_t` (the
  third argument is null); `sigtimedwait` is the take call plus an event
  set, not one call.
- **616 (2026-12-26): done; QEMU verified locally, CI pending.** An EL1
  panic now keeps, in the retained crash record and without allocators or
  VFS: registers, the backtrace, a 16 KiB stack window, the page around
  the fault address and 512 bytes behind every register that points into
  mapped normal memory (address translation first; PAN cleared only for
  the copy). After a warm reset `/data/kernel.core` holds one load segment
  per region and a note with each frame named by the kernel's own symbol
  table, so `ucrash` needs no symbol file; `ucrash CORE mem=xN|ADDRESS`
  shows recorded memory. `panictest null|write|undef|bug|align` seeds five
  panics; each gave a core with the right exception class, the probe and
  its caller in the backtrace, 8–10 memory regions and the marker at x0
  (`test-crash-dump-qemu.py`); the existing panic and EL0 core checks
  pass. Open: only boot-CPU panics were seeded (a worker's stack is outside
  the recorded window), and the dump lives in RAM until the next boot, so
  a cold power cut loses it.
- **620 (2026-12-26): done; QEMU verified locally, CI pending.** QEMU test
  kernels (`-FaultInject`, not Pi images) fail chosen operations from one
  seeded policy (`lib/fault_policy.c`, host tested): `faultinject SITE
  PERMILLE [SEED]` for user page allocations (fork copies, faults and 2 MiB
  blocks), block reads and writes, and inbound and outbound frames.
  `FAULTCHK.ELF` (app 173) keeps working through faults and fails only on
  corrupted data. `test-fault-inject-qemu.py` injected 19,697 faults:
  a failed block write stops OurFS v7 writing until journal replay and
  `poweroff` refuses, and after a power cut the volume replays and checks
  clean; read faults fail checks and program loads with I/O errors; a UDP
  flood and a 128 KiB TCP echo run through dropped frames (TCP intact);
  fork storms run under failing user pages. No corruption, panic, hang or
  page leak, and every workload passes again afterwards. Open: the kernel
  heap is not a site (it needs a per-syscall scope).
- **591 (2026-12-26): done; QEMU verified locally, CI pending.** Libc
  follows `TZ` (`user/runtime/tz.c`): a compact table of about 60 named
  zones with their current rules, POSIX rule strings with the `Jn`, `n`
  and `Mm.w.d` forms, `tzset`, `localtime`, `localtime_r`, a `TZ`-aware
  `mktime`, `timegm`, and `%Z`, `%z` and `%s` in `strftime`
  (`tests/tz_host.c`). `date` (app 172) prints local time; with UTC set
  30 s before the 2026 US change it read 01:59:31 EST and then 03:00:03
  EDT, and 13 fixed instants matched (`test-date-qemu.py`). Kernel UTC is
  now a disciplined nanosecond clock (`lib/ntp_clock.c`): only the first
  sync and forward offsets over 128 ms step it; other offsets are slewed
  at most 500 ppm and the frequency follows the leftover offset, within
  500 ppm. `ntp start IPv4 [PORT [POLL]]` (`kernel/core/ntp_client.c`)
  polls every 16 s with a burst of four requests and keeps the shortest
  round trip. Against a host server running 100 ppm fast, over 30 minutes
  the guest stepped once, settled at about +100 ppm, and every request
  after four minutes measured within 0.667 ms of the server (median
  0.189 ms, per burst of four; `test-ntp-qemu.py`, 8 minutes in CI). Open: the zone
  table has no history; one NTP server, no authentication; EL0 sees whole
  seconds only.
- **606 (2026-12-26): done; QEMU verified locally, CI pending.** `uprof`
  (app 171) profiles a program run as a debug child. Two ptrace operations
  were appended: `UOS_PTRACE_PROFILE` starts sampling and
  `UOS_PTRACE_SAMPLES` reads the samples, also after the child exited and
  before it is reaped. At every timer interrupt that preempts the child in
  user mode, `kernel/process/profile.c` records the pc, the link register
  and up to six return addresses from the frame records, reading only
  mapped pages; both the single-CPU tick and the multicore round sample.
  The shared core gained `arch_frame_fp`, `arch_frame_link` and the
  frame-record offsets on all four architecture headers. `uprof` resolves
  user symbols from the program's `.SYM` file, prints the top functions,
  and writes collapsed stacks (flame graphs) and a Chrome/Perfetto trace.
  On a 3 s hot loop it took 680 samples, 100 % in `uprof_hot_loop`, with
  the call path `_start;app_main;uprof_hot_loop`
  (`test-uprof-qemu.py`, userland CI group). Open: samples come from the
  scheduler timer, not the PMU (that needs PMU interrupt routing on every
  CPU); kernel symbols are not resolved; like the other debug tools it
  runs in the single-CPU shell, because debug children are refused during
  multicore rounds.
- **584 (2026-12-26): done; QEMU verified locally, CI pending.** Idle CPUs
  choose between WFI and PSCI `CPU_SUSPEND` standby (power state 0) with a
  governor (`kernel/scheduler/idle_governor.c`, host tested): the expected
  idle length is the next known timer event, capped by a running average of
  the CPU's recent idle periods, against a 1 ms target residency.
  `smpstart` enables the state when PSCI reports `CPU_SUSPEND`, and a
  refused call turns it off. `cpuidle` reports time and entries for WFE,
  WFI and `CPU_SUSPEND` on every CPU. Over a 10 s window an idle four-CPU
  guest spent 100.0 % of its online time in `CPU_SUSPEND` (99.9 % on the
  boot CPU), and a multicore FPCHK run still passes
  (`test-idle-states-qemu.py`). Timer latency stays within budget
  (`test-cyclic-qemu.py`: p99 2639 us, max 10464 us). Open: QEMU implements
  the standby state as WFI, so the test checks the governor's choices, not
  power; powerdown states, which need a resume entry and saved context, are
  not used; Pi images keep WFI until a capture exists.
- **585 (2026-12-26): done; QEMU verified locally, CI pending.** Every CPU
  counts its progress (scheduling-loop turns, exceptions from user mode,
  idle waits, guest exits) and its timer interrupts
  (`kernel/core/lockup.c`, policy in `kernel/scheduler/lockup_policy.c`
  with host tests). A CPU that takes timer interrupts but makes no progress
  for 2 s is a soft lockup, reported by its own interrupt with the
  interrupted backtrace. An armed CPU whose two counters both stop for 5 s
  is a hard lockup, reported by another CPU: the boot CPU watches the
  workers, and the lowest armed worker watches the boot CPU. A routed worker
  keeps a 500 ms watchdog deadline, also when idle. There is no NMI (the Pi
  5's non-secure GIC-400 cannot raise FIQ at EL1), so a hard report's
  backtrace starts where the CPU masked interrupts: the outermost
  `irq_save()` caller or the exception it entered. `lockuptest` seeds four
  hangs (soft and hard, on the boot CPU and a worker); each was reported
  once with the probe in its backtrace, after 2.0 and 5.0 s, and then
  recovered (`test-lockup-qemu.py`, also on the KASAN and race-detector
  kernels). Unexpected `LOCKUP:` lines now fail every `Console` test, the
  shell sessions and the soak. A one-hour four-CPU soak passed 662
  iterations with no report, beside the old kernel's 663. The `-icount` benchmarks moved by at most 1.8 %. Open: the
  boot CPU's soft check skips monitor commands, which may legitimately run
  for minutes; a 2–5 s stretch with interrupts masked is reported by neither
  check; Pi images build without it until a capture exists.
- **621 (2026-12-25): done; verified locally, CI pending.** Tests record
  results with `record_metric()` into `OUROS_METRICS_FILE`. The CI
  `performance-history` job compares them with the median of the last 10
  commits, kept in the Actions cache and written by `main` only, and prints
  the before and after numbers. A gated result more than 5 % worse fails
  the run. Raw QEMU times on shared runners vary more than that: the THP
  speedup alone ranged from 8× to 12× here. So the gate uses
  `perf-benchmarks-qemu.py` under `-icount`, where two runs agree within
  0.1 %: boot to monitor-ready, the PERF suite, and a 64 MiB fill with THP on
  and off. Real-time results from five suites are tracked and reported.
  `perf-history.py` was checked on a synthetic 13.5 % regression, which it
  failed with the numbers.
- **619 (2026-12-25): done; the soak scripts verified locally, the weekly
  workflow pending its first run.** `soak-smp-qemu.py` gains `--cpus 4|8`,
  a least-squares free-page trend (at most -32 pages/hour) beside the
  first-to-last check, and `--report` (Markdown). Eight CPUs needed the
  kernel itself: the worker limit rises from 3 to 7 (run-queue lanes 8,
  OurHV host slots 8), and the CPU-time ABI record keeps its four entries.
  A one-iteration soak on eight CPUs passes, with 12 FPCHK migrations, CPU
  cycling and a fork storm. The four-CPU suites still pass. `soak.yml`
  runs weekly: it finds the latest main run with fixtures, runs three
  chained four-hour links (`soak-link.yml`) on four and on eight CPUs,
  opens an issue with the console log on failure, and publishes the
  combined trend report.
- **564 (2026-12-25): done; QEMU verified locally, CI pending.** QEMU
  builds seal `__ro_after_init` data read-only before startup; the page
  tables, vectors and syscall dispatch were read-only already. The seal
  rewrites the read-only kernel tables through a writable arena alias.
  The image is mapped in 4 KiB pages, so no block needed splitting. C is
  built with `-mbranch-protection=standard`, with 2746 signing functions
  and 737 `BTI C` pads. On `-cpu max`, instruction key A and EnIA turn on
  once the MMU is on, and kernel text is guarded with GP. Two ordering
  findings: EL1 needs HCR_EL2.APK and API, and no signed frame may span the
  MMU enable, because the PAC depends on the translation regime.
  `hardentest` faults and contains a store to sealed data, a forged return
  address and a branch to a non-landing pad (`test-hardening-qemu.py`). The
  fd-race, broker-share, SMP lifecycle, KASAN and lockdep suites pass on
  `-cpu max`. The lockdep suite first showed that QEMU emulates each PAC in
  software: the sanitizer hooks, which run on every access, now get landing
  pads but no return signing, and keyring signing on the debug kernel takes
  9.4 s again instead of more than 60. Open: user processes share the kernel's key A (EL0 does not
  use PAC today), and the Pi images keep the protections off until a
  capture exists.
- **566 (2026-12-25): done; QEMU verified locally, CI pending.**
  `build.ps1 -DataRaces` builds a `-DebugMemory` kernel with a KCSAN-style
  watchpoint sampler in place of the address sanitizer. GCC cannot combine
  the two, so this is a separate build of the same debug profile rather
  than part of every `-DebugMemory` kernel. GCC's `-fsanitize=thread`
  routes every access to `kernel/memory/races.c`. Plain reads, and plain
  writes that are unaligned or wider than a word, arm watchpoints, and a
  conflicting write from another CPU that also changes the value is
  reported with both pcs. `kcsantest` found the seeded race after about
  200 ms on four CPUs, with both accesses resolving to the probe's loop
  (`scripts/test-kcsan-qemu.py`). The existing four-CPU suites ran on that
  kernel and reported no race: fd-race had no race in 14618 watched
  samples, and broker-share had none in 59404, with its fork-storm budgets
  scaled 4x for the slower kernel. Normal builds are byte-identical. Open:
  the sampler does not model memory ordering. Like KCSAN, it finds
  concurrent conflicting accesses, not missing barriers.
- **565 (2026-12-25): done; QEMU verified locally, CI pending.** QEMU
  `-DebugMemory` kernels shadow all of the first RAM bank at a fixed offset
  (`0x42200000` holds the shadow of `0x40000000`), so GCC's stack redzones
  and fake frames, registered globals and freed pages are checked as well
  as the heap. Pages and heap objects record allocation and free
  backtraces. Twelve seeded bugs (`kasantest`) are each reported with the
  kind, the access and the backtraces, and contained:
  `scripts/test-kasan-qemu.py` resolves them with the ELF to their probes.
  The normal `handoff-test` and `rpi5` kernels are byte-identical before and
  after (same commit stamp). The existing `-DebugMemory` suites pass with it
  (hardening, vmaudit, worker-io, lockdep, fd-race, broker-share). Two
  sanitizer bugs found on the way, both mine, were fixed: a reused fake
  frame kept the 0xf5 shadow of its previous owner, because the prologue
  writes only nonzero shadow words, and the compiled epilogue clears a
  flag through the frame's last word, which the allocator must set. The
  worker I/O suite then showed that EL1 task stacks need 32 KiB with the
  redzones, and that lockdep refuses lock words in fake frames unless the
  reserved region is mapped write-back; both are done. Open:
  per-thread kernel stacks are off in these builds, because their heap-arena
  addresses are outside the shadow.
- **567 (2026-12-25): done; QEMU verified locally, CI pending.** Transparent
  2 MiB blocks are on by default (`thp off` still turns them off). When an
  address space has no 4 KiB page that reclaim can swap, reclaim splits one
  transparent block into pages, which later passes age and swap. Fork splits
  the parent's transparent blocks first, so the child shares their pages
  copy-on-write instead of copying 2 MiB at a time. With no user slice
  running, each idle wait collapses one fully populated slot back into a
  block. A slot qualifies when all 512 pages are resident, private and
  unshared, a read-write anonymous area covers the whole slot, no I/O pin
  touches it, and free memory is above the high watermark by two blocks.
  `thp` now reports `collapses=` and `reclaim_splits=`. Tests:
  `tests/user_vm_host.c` covers collapse with the data kept and its
  refusals (policy off, a hole, a page shared with a child, a swapped page,
  a partial area, low memory), the fork split and the reclaim split. A
  mutation that turns the default off, or one that stops reclaim splitting,
  fails it. `scripts/test-thp-qemu.py` checks that the boot default is on
  and that `PERF.ELF collapse 16` (16 MiB faulted in 4 KiB pages) gets 8
  slots collapsed with its data intact. It also asserts the fill speedup: at
  least 6×. Task 541 measured 11×, but on this host the old and new kernels
  both range from 8× to 10× (134–159 ms against 1.30–1.39 s), so the floor
  allows for host noise. The reclaim and OOM policy tests pass with the
  policy on. The swap test's 768 MiB working set verified every page with
  no swap error; its last step, `swapoff` then reusing a swap file name,
  found a separate `swapoff` bug: OurFS v7 is copy-on-write, so a long-used
  swap file is spread across the volume, and unlinking it needed more bitmap
  sectors than one transaction can stage. `swapoff` now unlinks each file
  while it is open; the last close reaps the orphan in bounded steps. With
  that fix the whole swap test passes with the policy on (768 MiB in a 256
  MiB guest in 787 s, 294070 pages out, 154112 back, no swap error). The OOM test
  needed an OOMCHK fix (72c804f): it failed on the old kernel too.

## Pi 5 captures when hardware returns

These tasks change behaviour that QEMU cannot confirm on the Pi 5. Each one
stays below **works** until its capture exists.

- **562, 563, 564:** the upper-half kernel, image relocation, read-only data
  and PAC and BTI on the Cortex-A76 with the Pi firmware's memory map.
- **570:** USB and SD synchronous storage fallback with fsync and reboot
  on the Pi 5.
- **572, 573:** a v7-only root on spare media with a power cut.
- **580, 581, 584:** multicore by default, the one-thread tick stop and PSCI
  idle states with the Pi firmware.
- **587, 588:** networking on any CPU and IPv6 on the Pi's Ethernet.
- **598–602:** the desktop, fonts, audio and input on HDMI with a USB
  keyboard and mouse.

## Not in this plan

Drivers for the frozen Pi-only paths (RP1, xHCI, SDHCI interrupts), Wi-Fi
and Bluetooth bring-up, the camera pipeline and GPU acceleration all need
the hardware and wait until the freeze is lifted. Porting large third-party
software (a Linux binary compatibility layer, GCC or LLVM) is out of scope.
The plan builds OurOS's own tools instead.
