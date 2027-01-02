# QEMU debugging and reliability

Build the firmware-handoff kernel and a disposable boot image with EL0 symbols.
Run the automated QEMU check with Python 3.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
$result = @(powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -BuildOnly -DataVersion 5 -CrashSymbols)
$result | Write-Output
$image = ($result | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1) -replace '^IMAGE: ', ''
if (!$image) { throw 'Missing test image' }
python scripts/test-qemu-diagnostics.py $image
```

The test copies the disk image before booting. It uses the regular console on
UART0 and connects GDB to UART1 over a loopback TCP socket. The GDB stub is
opt-in through `ouros.debug=on` and starts at the `debugbreak` monitor command.
It exposes the boot CPU's integer registers, mapped Normal memory, two hardware
breakpoints, two hardware data watchpoints, and architectural single-stepping in EL1 and EL0.
Use GDB's `watch -l`, `rwatch -l`, or `awatch -l` on a byte range contained
within one aligned eight-byte word. Use the stub with
secondary CPUs parked and keep the debugger connection local. Use `detach`
to release the debugger and continue.

## On-device EL0 debugger

`uasm -g MAP SOURCE -o PROGRAM` and `ucc -g MAP SOURCE -o PROGRAM` emit native
source-line maps for standalone executables. In the shell, run
`udbg PROGRAM [MAP SOURCE]` to launch an owned child stopped at its entry point.
`regs`, `dis`, and `peek ADDRESS` inspect the current state. `break ADDRESS`
and `delete ADDRESS` manage instruction breakpoints. Use `line NUMBER` for a
mapped source breakpoint, `step` for one instruction, `next` for one source line,
and `cont` to resume. `skip` advances past an explicit BRK and `quit` reaps a
live debuggee.

Tracing is available for explicitly launched standalone children on the boot CPU.
Breakpoints modify a private copy of executable text through the kernel. The
target can read and execute its text while the debugger is attached.

For a program built with GCC's `-g` (DWARF 4 or 5) and left unstripped,
`udbg` reads the line, frame and variable information from the program
itself ([user/runtime/dwarf.c](../user/runtime/dwarf.c), task 605):

```text
break dbgdemo.c:22      break FUNCTION   delete FILE:LINE   a source breakpoint
next                    to the next line, running calls to their return
bt                      frames unwound by .debug_frame, with file and line
locals                  parameters and variables, typed (ints, characters,
                        pointers, structures one level deep)
print NAME              one local, or a global from the symbol table
watch NAME              a hardware watchpoint on a local's or global's word
```

A watchpoint stays armed across breakpoint and step stops until it fires
(before the store completes) or `unwatch` clears it. `DBGDEMO.ELF` is built
with `-O0 -g` and kept unstripped for this. `scripts/test-udbg-qemu.py` types
a 25-command session and compares the output, with addresses masked, to
[tests/fixtures/udbg-session.txt](../tests/fixtures/udbg-session.txt); the
`dwarf` host suite checks the reader against a fixture built by the Arm
toolchain and against 3,000 corrupted copies. Not read: `.eh_frame`, split
DWARF, location lists (optimized code), floating-point values and arrays.

`scripts/build.ps1 -Target handoff-test -DebugMemory -KeepBuildFiles`
builds an opt-in GCC debug kernel in `build/debug-memory/handoff-test`.
Compiler checks use heap shadow state to detect reads and writes into
redzones and freed regions. The debug heap gives each allocation guard
pages, unmaps backing at free, and advances through a finite 1 GiB virtual
arena without reusing freed addresses during that boot. The compiler's
strong stack protector uses a separate guard for each kernel task
context. It also checks the monitor and secondary CPU stacks.
`scripts/test-qemu-memory.py --image $image` checks the regular and debug
builds with GDB and separate guests for each deliberate fatal test.

With `ouros.crash=on` or the monitor command `crash on`, the next EL0 fault
records registers, up to sixteen frame addresses and one resident stack page.
An adjacent `.SYM` generated from the matching ELF supplies names. EL1
exceptions print a bounded frame-pointer trace from symbols embedded in the
kernel. The fatal path records the crash in reserved RAM. A warm reset that
preserves RAM allows the monitor to write it to disk after mounting `/data`.
The monitor writes `/data/user.core` or `/data/kernel.core`, replacing the
previous file of the same kind. `crashsave` retries a pending write. Core
files contain registers and stack contents and should be treated as private.

After mounting `/data`, run `crashinfo` to read the last persisted crash
summary, including the affected executable or kernel, fault registers,
and up to eight recent flight markers. Run `trace start` before an
authorized test fault to collect those markers. The summary replaces a
single bounded file. Its save runs from the monitor and reports a
storage failure without blocking boot.

On AArch64 QEMU, `storageinfo` shows VirtIO block request totals, reset
and retry counts, the last eight outcomes and the last failed or retried
operation.
`blkdiag read` performs a diagnostic read of the final sector. A failed
read can make one retry after a reset acknowledgment and matching device
geometry. Writes and flushes are never replayed automatically.

`SVCFUZZ.ELF` exercises the syscall dispatcher with a fixed seed, invalid
handles, unaligned futex addresses, and pointer ranges that cross a mapping
boundary. Its thread checks use a shared futex word. Each of the four QEMU
instances has a separate address space and cleans up its worker thread. This
coverage is scoped to the chosen selectors and operands for each syscall.

The host block model runs 5,000 seeded cuts per filesystem. It models rejected
writes, reordered persistence within a flush interval, and partial sectors.
The v6 test requires a byte-for-byte old or new checkpoint and an unchanged
second file. The FAT32 test preserves the volume and an unrelated file, and
reports detected metadata failures separately from successful reads.

For an alternate cross-build, set `$clang` to the directory containing
`clang.exe` and `ld.lld.exe`. The build keeps the Arm GNU headers and uses the
Arm GNU inspection tools. Clang build outputs go under `build/clang`.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -Compiler Clang -ClangDirectory $clang
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-apps.ps1 -Compiler Clang -ClangDirectory $clang
$env:OUROS_CLANG = Join-Path $clang 'clang.exe'
$env:PATH = "$clang;$env:PATH"
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-host.ps1 -Image $image -HostCompiler (Resolve-Path scripts/clang-sanitize.cmd).Path
```

## In-kernel unit tests

The monitor command `ktest [memory|scheduler|vfs]` runs the in-kernel unit
tests in `kernel/ktest` on the live kernel: the page allocator and heap, the
scheduler queues and EDF admission, and the RAM filesystem. Each case prints
`KTEST PASS` or `KTEST FAIL` with the failing file, line and condition, and
a summary line ends the run. Only the diagnostic kernel profile includes the
cases. The same suites build natively in `tests/ktest_host.c`
(`scripts/test-ktest.ps1`, part of `scripts/test-host.ps1`), and
`scripts/test-ktest-qemu.py` runs them on Cortex-A53 and Cortex-A76, first on
the boot CPU and then with all four CPUs online. A new case goes into one of
the suite files (or a new one listed in `kernel/ktest/runner.c`) and must
restore whatever state it changes.

## Per-thread kernel stacks

With `OUROS_THREAD_KERNEL_STACKS` (the default for the QEMU virt and
handoff-test kernels; `scripts/build.ps1 -ThreadKernelStacks on|off|auto`),
each EL0 thread takes its exceptions on its own 64 KiB kernel stack. The
stacks live in the top 64 MiB of the kernel heap arena, each in the upper
half of a 128 KiB slot whose lower half is never mapped. The EL1 synchronous
vector checks the stack pointer before it stores the frame: a pointer in a
slot's lower half means the stack overflowed, and the CPU moves to a per-CPU
emergency stack and prints `FATAL: kernel stack overflow` with the stack
range, PC, fault address and the owning process, then halts.

`kstackinfo` prints the live, peak, allocated and freed counts and the
deepest use seen when a stack was released (each stack is painted when it
is mapped). The diagnostic kernel's `kstacktest` runs a recursion on a
fresh kernel stack, and `kstacktest overflow` deliberately overflows one.
`scripts/test-kernel-stacks-qemu.py` covers 1,000 thread create and exit
cycles, four-CPU system calls, services that wait and end during sessions,
and the overflow report.

`kstackinfo` also counts kernel waits: `parked` is how many system calls
waited inside the kernel (task 524; today the sleep calls on the boot
CPU) and `resumed` how many the kernel loop continued. The two match when
every wait has finished. Services never park: they outlive the session they
wait in, and the monitor's service step would enter a parked one at EL0.

## Console transmit ring

With `OUROS_CONSOLE_TX_RING` (the QEMU kernels by default;
`scripts/build.ps1 -ConsoleTxRing on|off|auto`), console output that finds
the PL011 transmit FIFO full waits in a 4 KiB ring instead of busy-waiting,
and the boot CPU's timer tick moves it into the FIFO. `uarttx` prints how
many bytes went straight out, through the ring or synchronously, how often
a full ring had to wait, and the ring's peak and current depth.
`uarttx throttle N` lets only N bytes per tick into the FIFO, which is how
`scripts/test-console-tx-qemu.py` simulates a slow serial line in QEMU;
`tests/pl011_tx_host.c` checks the ring against a simulated FIFO.

## Kernel compute jobs

`computeinfo` reports the long kernel computations that ran as preemptible
compute jobs while their callers waited (task 526): how many completed, in
how many steps (each step ends at a timer tick or at completion), how many
ran inline because no kernel wait was possible (multicore slices, services,
no timer), and whether one is running. `scripts/test-kernel-compute-qemu.py`
runs SECCHK keyring and checks the counts and the `UOS_SYS_KEYCTL` blocking
time in `kernellatency`.

## Brokered calls and worker file reads

In multicore rounds a system call either runs on the calling CPU or ends
the slice, and the boot CPU finishes it at the round boundary (it is
brokered). `kernellatency` ends with `Kernel latency slice calls local=N
brokered=M brokered_permille=P` and one `Kernel latency brokered svcN`
line per call number that was brokered, most brokered first;
`kernellatency reset` clears these too. `fileinfo` prints `Worker cached
reads` with the outcome of every read a worker tried locally: `hits`, or
the reason it was brokered (`busy`, `handle`, `mapped`, `source`, `lock`,
`boot_plan_miss` for a `/boot` page not cached yet, `v7_revision` and
`v7_window` for the checked v7 window, `ramfs`).
`scripts/test-vfs-local-qemu.py` checks both on four CPUs (task 528).

`proc_broker_owns()` in `kernel/process/sched_broker.c` is the table of
calls the broker owns: only the call numbers it lists as shared may run on
the calling CPU. `Kernel latency broker owns=N shared=M violations=V`
reports it, each `brokered svcN` line says `owner=broker` or
`owner=shared`, and a call the table gives the broker that still ran
locally counts as a violation (with `last=svcN`).
`scripts/test-broker-share-qemu.py` (task 531) runs four fork storms,
boot-file reads and a descriptor race on four CPUs, requires no
violation, memory, heap, kernel stack, ASID and file counts back at their
baseline, and a brokered share at or below
[`docs/kernel-broker-budget.json`](kernel-broker-budget.json), which may
only go down.

## Lock validator

`-DebugMemory` kernels check every `smp_lock` acquisition (task 527).
Locks with a named class (`smp_lock_acquire_class`) use it; any other lock
gets a class of its own the first time it is taken. The first order seen
between two classes is kept with the call site that created it. These
print a `LOCKDEP:` line and are counted:

- an acquisition in the reverse order (`order inversion`, with the site of
  the held lock and of the first order);
- a sleep or kernel wait while a lock is held;
- a lock taken inside an IRQ handler (no lock is IRQ-safe today);
- binding an atomic lock word that is not in cacheable memory (ADR 0002).

`lockdep` prints the counts and the number of classes. `lockdepcheck`,
`lockdepcheck sleep` and `lockdepcheck irq` seed one fault each and must
report it. KASAN-lite reports now include the PC of the faulting access.

## Whole-kernel address sanitizer

QEMU `-DebugMemory` kernels (`virt` and `handoff-test`) check the whole
kernel, not only the heap (task 565). One shadow byte describes 8 bytes of
the first RAM bank. The shadow of RAM at `0x40000000` starts at `0x42200000`,
above the image and the DTB, and the boot reserves RAM/8 there plus
tracking tables (about 36 MiB for a 256 MiB guest). GCC is given
`-fasan-shadow-offset=0x3a200000` with stack, global and use-after-return
instrumentation. What is checked:

- **Stack:** compiled redzones around arrays and address-taken locals.
  Functions with such locals run on fake frames from a per-CPU pool, and
  a frame stays poisoned after it returns until its slot is reused.
- **Globals:** each module's constructor registers its globals and the
  redzone after each one is poisoned. `.init_array` is kept in the linker
  scripts and run at boot. Other builds have no constructors, so nothing
  moves.
- **Pages:** the page allocator poisons a page when its last reference goes
  and records the allocation and free backtrace of every page.
- **Heap:** the existing page-granular heap shadow and guard pages. Each
  object also records allocation and free backtraces.

A report names the bug kind, the access (read or write, size, address and
PC) and a backtrace of the access. Heap and page bugs add the object and its
allocation and free backtraces. Globals add the name and module, and stack
bugs add the frame's function and its variables. An access bug stops the
kernel. A double or invalid free is reported, and the allocator refuses it.

`kasaninfo` prints the shadow, the registered globals and modules, and
whether use-after-return detection is on. `kasantest` runs twelve seeded
bugs from `kernel/memory/kasan_probes.c` and contains each one: heap
overflow (write and read), heap underflow, heap use after free (read and
write), heap double free, page use after free, page double free, global
overflow (write and read), stack overflow and stack use after return.
`scripts/test-kasan-qemu.py` resolves every backtrace with the kernel ELF
and checks that it points at the probe. Those kernels use per-CPU kernel
stacks, as Pi images do: the per-thread stacks live in the heap arena,
outside the shadowed RAM. The redzones need more room, so secondary CPUs
get 16 KiB stacks and EL1 tasks 32 KiB. The reserved region is mapped
write-back, because fake frames hold lock words and atomics. Normal and Pi
builds are byte-identical with and without this code.

## Performance history

CI keeps a history of performance results per commit (task 621). Tests call
`record_metric(name, value, unit, better, gate)` from
`scripts/test-qemu-diagnostics.py`; with `OUROS_METRICS_FILE` set (each
`windows-qemu` group sets it), each call appends one JSON line. The
`performance-history` job collects them from every group, restores the
history from the Actions cache, and runs `scripts/perf-history.py check`.
That compares each result with its median over the last 10 commits,
prints the before and after numbers, appends this commit, and saves the
history (pushes to `main` only).

A gated metric that is more than 5 % worse fails the run. Raw QEMU times
on a shared runner vary by more than that, so gated results come from
`scripts/perf-benchmarks-qemu.py`, which runs under `-icount` (guest time
counts instructions). Two runs agree within 0.1 %: boot to
monitor-ready from the kernel's own timeline, the default `PERF.ELF`
suite (page faults, memcpy, pipe, fork) and a 64 MiB fill with THP on and
off. The THP, page-cache, swap, timer-wakeup and kernel-latency suites
record their real-time results as tracked metrics, which are reported but
never fail a run.

## Data race detector

`scripts/build.ps1 -Target handoff-test -DataRaces` builds a `-DebugMemory`
kernel into `build/debug-races/` with a data race detector instead of the
address sanitizer, because GCC cannot combine the two (task 566). With
`-fsanitize=thread`, every plain, volatile and atomic access calls the
runtime in `kernel/memory/races.c`. It is a KCSAN-style watchpoint sampler:

- about one plain read in a thousand per CPU arms one of 16 watchpoints.
  Plain writes are watched only when they are unaligned or wider than 8
  bytes, because aligned word writes count as atomic, as in KCSAN. The
  runtime snapshots the value, waits 25 µs with interrupts masked, then
  disarms the watchpoint and reads the value again;
- every access on another CPU checks the armed watchpoints, and a write
  that overlaps one, plain or marked, records its pc;
- a race is reported when a write hit the watchpoint and the value
  changed: `KCSAN: data race on N bytes at ADDR: read by cpu=A pc=..., write
  by cpu=B pc=... value OLD -> NEW`, with the watcher's backtrace. Each pair
  of pcs is reported once. A change with no hit (DMA, assembly or an
  uninstrumented file) is only counted.

Volatile and atomic accesses are marked and never arm a watchpoint. The
runtime performs the atomics itself. `kcsaninfo` prints the counters.
`kcsantest` has every CPU increment one plain counter
(`kernel/memory/race_probes.c`) until the race on it is reported, for up to
60 s. Start the secondary CPUs first (`irqinit`, `timerstart`, `smpstart`,
`smpirq on`). `scripts/test-kcsan-qemu.py` checks that, and
`test-fd-race-qemu.py` and `test-broker-share-qemu.py` take `--check-races`
to run their four-CPU workloads on this kernel and require no race.

## Lockup detection

QEMU kernels (`build.ps1 -Lockup auto`, on for `virt` and `handoff-test`)
watch every CPU for lockups (task 585, `kernel/core/lockup.c`). Each CPU
counts its own progress (returns to its scheduling loop, exceptions from
user mode, idle waits, guest exits) and its own timer interrupts:

- a **soft lockup** is a CPU that keeps taking timer interrupts but makes
  no progress for 2 s. Its own timer interrupt reports it with the
  backtrace of the interrupted code: `LOCKUP: soft cpu=N stuck_ms=M pc=...`;
- a **hard lockup** is an armed CPU whose progress and timer interrupts
  both stop for 5 s, so it ran with interrupts masked. Another CPU reports
  it: the boot CPU watches the workers and the lowest armed worker watches
  the boot CPU (`LOCKUP: hard cpu=N stuck_ms=M seen_by=cpuK`). There is no
  NMI (the Pi 5's non-secure GIC-400 cannot raise FIQ at EL1), so the
  backtrace starts where the CPU masked interrupts: the outermost
  `irq_save()` caller, or the exception it entered, plus the latest
  `irq_save()` caller;
- `LOCKUP: cpu=N recovered after M ms` follows when the CPU moves again.

CPU 0 is the boot CPU; CPU N is worker slot N-1. The boot CPU counts as
armed from `timerstart`, a worker while its local timer is routed
(`smpirq on`). A routed worker keeps a 500 ms watchdog deadline, also when
idle, so it wakes twice a second to check itself and the boot CPU. The boot
CPU's soft check runs in the monitor loop and during user rounds, but not
while a monitor command runs, since commands are synchronous and may take
minutes. Reports are written straight to the UART.

`lockupinfo` prints the counters per CPU. `lockuptest soft|hard [cpu]`
seeds a hang on the boot CPU (0) or a routed worker: a spin without
scheduling, or with interrupts masked. `scripts/test-lockup-qemu.py` checks
that four CPUs stay quiet while they start, idle and run a multicore app,
that each seeded hang is reported once with the probe in its backtrace,
and that each recovers. `soak-smp-qemu.py` fails on any lockup report.

## Sampling profiler

`uprof [-o PREFIX] PROGRAM [ARGS...]` (task 606) runs a program as a
debug child and asks the kernel to sample it (`UOS_PTRACE_PROFILE`). At
every timer interrupt that preempts the program in user mode the kernel
records its pc, its link register (a leaf function's caller) and up to six
return addresses from its frame records; the walk reads only mapped pages
and stops at the first bad record (`kernel/process/profile.c`, at most
2,048 samples). After the program exits, `uprof` reads the samples
(`UOS_PTRACE_SAMPLES`), resolves them with the program's `.SYM` file
(images built with `-CrashSymbols`), and prints the functions that held
the most samples. It writes `PREFIX.folded`, collapsed stacks with counts
for flame graph tools, and `PREFIX.json`, a Chrome trace that Perfetto
opens (one slice per function). Files on `/tmp` are limited to 4 KiB, so
write larger profiles under `/data`. `uprof burn MILLISECONDS` is a known
hot loop; `scripts/test-uprof-qemu.py` checks that it holds at least 80 %
of the samples with the full call path. Like `udbg` and `ustrace`, `uprof`
works in the single-CPU shell (`appshell`): debug children are refused
during multicore rounds. Samples come from the scheduler timer; PMU
overflow sampling and kernel symbols are not used yet.


## Fault injection

QEMU test kernels (`scripts/build.ps1 -FaultInject auto`, on for `virt`
and `handoff-test`; Pi images leave it out) can make chosen operations
fail on purpose ([kernel/core/fault_inject.c](../kernel/core/fault_inject.c)):

```text
faultinject SITE PERMILLE [SEED]   arm a site; 0 disarms it
faultinject off | reset            disarm all | zero the counters
faultinject                        calls and injected faults per site
```

| Site | Where | What the caller sees |
| --- | --- | --- |
| `userpage` | `page_alloc_user`: user memory, fork copies, program loading | an out-of-memory error or the process stopped |
| `blockread` | `block_read_window` | `BLOCK_IO` (storage I/O error) |
| `blockwrite` | `block_write` | `BLOCK_IO` |
| `netrx`, `nettx` | `firewall_frame_on`, for every inbound or outbound frame | the frame is dropped |

One seeded xorshift stream decides every site
([lib/fault_policy.c](../lib/fault_policy.c), host tested), so a seed
replays the same failures for the same calls. `FAULTCHK.ELF` keeps working
through faults and fails only if data comes back different from what it
wrote: `files COUNT` on `/data`, `udp IPv4 PORT COUNT` and `tcp IPv4 PORT
BYTES` against echo servers.

`scripts/test-fault-inject-qemu.py` checks each path. A failed block write
makes OurFS v7 refuse further writes until its journal is replayed, and
`poweroff` refuses to claim the data durable; after a power cut the volume
replays and checks clean. Read faults fail the checker, file reads and
program loads with I/O errors. A UDP flood and a TCP stream run through
dropped frames: lost datagrams are counted, the TCP stream arrives intact.
Fork storms run under failing user page allocations. Afterwards no page has
leaked, `vmaudit` passes and every workload passes again.

Open: the kernel heap (`kmalloc`) is not a site yet, since its failures need
a per-system-call scope to stay out of interrupt and boot paths.

## Kernel crash dumps

With `ouros.crash=on` (or `crash on`), an EL1 panic copies its state into
a retained RAM record ([kernel/core/crash.c](../kernel/core/crash.c)):
registers, ESR/FAR, up to 16 frame-pointer frames, a 16 KiB stack window,
the 4 KiB page around a data or instruction abort's fault address, and 512
bytes behind each register that points into mapped normal memory (checked
with an address translation first, never touching device memory). The
copy uses no allocator and no filesystem. After a warm reset, `datainit`
writes `/data/kernel.core`: an ELF core with one load segment per region
and a note in which the kernel named each backtrace frame from its own
symbol table, so the dump reads without a symbol file.

```text
panictest null|write|undef|bug|align    seed one EL1 panic (null load, store to
                                        read-only data, UDF, BRK, unaligned LDXR)
ucrash /data/kernel.core all            class, registers, named frames, regions
ucrash /data/kernel.core mem=x0         64 bytes of recorded memory at x0
```

`scripts/test-crash-dump-qemu.py` seeds all five panics, resets after each
and checks that `ucrash` reports the exception class, names the probe and
`crash_panic_test` in the backtrace, lists more than the stack, and shows
the marker each probe pointed x0 at.

## Tracing scripts

`trace run SCRIPT` compiles a one-line script
([lib/trace_script.c](../lib/trace_script.c)) to probe bytecode, verifies it
with the same verifier as loaded probe programs
([lib/probe_vm.c](../lib/probe_vm.c)), and attaches it to one tracepoint.
It runs whether or not the trace ring is recording.

```text
KIND [if FIELD ==|!=|<|> N] count|sum FIELD|hist FIELD [by FIELD]

KIND   syscall irq switch fault rx kswitch reclaim lock
FIELD  code value cpu elapsed caller
```

`code`, `value` and `elapsed` are the tracepoint's own fields (for
`syscall`: the number and its duration in counter ticks; `irq`: the INTID;
`switch`: the PID; `lock`: the lock address and the wait). `caller` is the
tracepoint's call site, a stack key that `trace show` names with the
kernel's symbols. Each CPU keeps a map of up to 32 keys with a count, a sum
and a log2 histogram (bucket b holds values from 2^(b-1) to 2^b - 1);
`trace show` merges them and prints the 16 largest rows, `trace off`
detaches the script. A script that does not compile is refused and the
active one stays.

```text
trace run syscall if code == 15 hist elapsed    sleep latency
trace run lock sum elapsed by code              lock waits per lock
trace run syscall count by caller               where system calls enter
```

`scripts/test-trace-script-qemu.py` runs ten scripts against workloads
with known results; `tests/trace_script_host.c` checks the compiler and
twenty unsafe programs the verifier rejects. Contended acquisitions of
ticket locks are traced like those of atomic locks.

## Kernel coverage

`scripts/build.ps1 -Target handoff-test -KernelCoverage` (GCC, QEMU only)
builds into `build/kcov/handoff-test` with `-fsanitize-coverage=trace-pc`:
every basic block in the kernel's own code calls
`__sanitizer_cov_trace_pc` ([kernel/core/kcov.c](../kernel/core/kcov.c)),
which sets the bit for its call site in `kcov_map`, one bit per 4-byte text
slot. `lib/` is left out (it is shared with user programs and measured by
the host suites), and so is `arch/aarch64/boot/reset.c`, whose PSCI call
loads x0 to x3 before a branch that would start an instrumented block. The
map sits in the retained RAM section, so a warm reset inside one QEMU run
keeps the earlier boot's blocks. The `kcov` monitor command prints how many
blocks have run and the map's address.

With `scripts/kcov` on `PYTHONPATH` and `OUROS_KCOV_DIR` set,
[scripts/kcov/sitecustomize.py](../scripts/kcov/sitecustomize.py) adds a
QMP socket and `-no-shutdown` to every AArch64 QEMU that boots such a
kernel, from any test script. It saves the map with `pmemsave` every two
seconds, before the harness kills QEMU, and when the guest powers off, then
lets QEMU exit. [scripts/kernel-coverage.py](../scripts/kernel-coverage.py)
finds each call in the ELF, assigns it to a source and function through the
linker map, ORs every saved map, writes `build/kernel-coverage/` and holds
the shared core (`kernel/process`, `kernel/syscall`, `kernel/scheduler`) to
[docs/kernel-coverage-floor.json](kernel-coverage-floor.json). Floors sit 5
points per file and 2 in total below the run that set them, because guest
timing varies; `--update` only raises them.

```text
python scripts/test-kernel-coverage.py build/ci-fixture/work.img [--update]
```

That builds the kernel, boots it once to check `kcov`, runs nine process,
syscall and scheduler suites and the `uprof` profiler test on it (one retry
for a suite that misses a timing budget), and merges. The `uprof` run makes
the `profile.c` floor independent of timer timing. The CI `kernel-memory`
group runs it. On
2026-12-27 the shared core reached 39.5% of its 12,501 blocks and the
kernel 23.1% of 56,460.

The host suites have their own floor: `python scripts/coverage-floor.py`
measures 19 kernel sources with gcov, including the `ramfs`, `memory`, pipe,
argument, environment, profile, futex, syscall policy and user heap suites,
against [docs/coverage-floor.json](coverage-floor.json) (total 88%).

## Syscall fuzzing

`SYSFUZZ.ELF` ([user/applications/sysfuzz.c](../user/applications/sysfuzz.c))
builds inputs of up to six system calls from the ABI's syscall IDs, leaving
out the calls that would end it, take the console, sleep or start programs.
Each argument is a constant, a pointer into a scratch page, a known bad
pointer, a path, a path's length or an earlier call's result, so handles
flow from call to call. Every input runs in a forked child that drops to
uid and gid 4242 (when run as root) and unveils only `/tmp/fz`, `/boot`,
`/proc` and `/dev`. The fuzzer prints each input before running it, so a
kernel crash leaves its cause on the console. On a `-KernelCoverage` kernel
`/proc/kcov` counts the blocks reached, and an input that raised the count
joins the corpus that later inputs mutate; elsewhere inputs are generated
without guidance.

```text
sysfuzz run SECONDS [SEED]   fuzz, then print the corpus
sysfuzz replay INPUT         one input; prints each call's result
sysfuzz replay -             inputs from the console, one call per line,
                             go after each input, end to finish
```

`scripts/test-syscall-fuzz.py --image IMAGE` boots AArch64, RV64 and x86-64
guests. On each it replays
[tests/fuzz/syscall/regressions.txt](../tests/fuzz/syscall/regressions.txt)
and checks
[tests/fuzz/syscall/conformance.txt](../tests/fuzz/syscall/conformance.txt),
where each input lists the results every architecture must return, or the
result per architecture where the RV64 and x86-64 runtimes still differ (15
of 25 today, mostly `UOS_ERROR` where the shared core returns `UOS_EFAULT`
or `UOS_ECHILD`; tasks 613 and 614 should remove them). Then it fuzzes each
architecture, AArch64 on the coverage kernel when
`build/kcov/handoff-test` exists. A failed campaign saves the last input to
`build/syscall-fuzz/crash-ARCH.txt`; once the bug is fixed, that input goes
into the regressions file. The CI `kernel-memory` group runs 45 seconds per
architecture. No campaign has crashed a kernel so far: guided runs of
2,900 to 11,000 inputs reached 1,000 to 2,300 new blocks, and a KASAN
kernel stayed silent through 3,685 unguided inputs.
