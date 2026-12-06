# Tracing and automated verification

## Flight recorder

The kernel monitor starts and exports a flight recording with these commands.

```text
trace start
flightview
trace stop
trace dump
```

Run the workload between the first two commands. Save the JSON between
the export markers and open it in Perfetto. The recorder retains 256 events
per CPU and reports the count overwritten during the capture. It records IRQ
IDs, EL0 and EL1 switches, instruction and data aborts, received Ethernet
frame metadata, and time spent handling EL0 syscall exceptions. Handler
duration excludes time spent waiting for a blocked syscall to resume.

`flightview` can summarize a live or stopped capture. It prints mean and
maximum syscall handler latency by syscall ID, timer preemption totals,
switch samples, and heap/slab and physical allocator churn since recording
started. Buddy-page traffic and per-CPU page magazine hits are listed
separately. The overwrite count tells how many samples fell out of the ring.

The architectural counter supplies timestamps. The export includes its
frequency and uses microseconds with three decimal places for trace event
timestamps. The measurements have the resolution of the architectural
counter. [Perfetto trace formats](https://perfetto.dev/docs/getting-started/other-formats)

## Live probes

```text
probe syscall default
probe rx default
probe syscall
probe rx
probe syscall off
probe rx off
```

The default syscall program counts handler durations in eight buckets.
Buckets are 1,024 ns wide and durations beyond the seventh boundary
accumulate in the final bucket. The RX program counts frames and bytes
entering the firewall. This includes frames later dropped by policy.
Replacing a probe starts a new set of counters.

Use `probe syscall load /boot/PROGRAM.BIN` or
`probe rx load /data/PROGRAM.BIN` to load a program. Instructions are
eight bytes, with one byte each for opcode, destination register, source
register, and auxiliary field, then a little-endian 32-bit immediate.
[Probe definitions](../include/probe_vm.h) and
[fixture examples](../scripts/test-flight-qemu.py) describe the encoding.

`CONTEXT` reads the syscall number or EtherType, handler nanoseconds or
frame bytes, and CPU index. The verifier checks definite initialization of
eight scalar registers and eight scalar stack slots over all control-flow
paths. A program of up to 64 instructions can have one backward branch
with up to 16 repeats. Helper operations can add to counters or record a
histogram bucket. The probe instruction set handles scalar values and
read-only event metadata.

## Concurrency model

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-concurrency-model.ps1 -HostCompiler .dist/host-gcc15/mingw64/bin/gcc.exe
```

The simulator explores two workers, a dispatcher, and a writer advancing
four RCU epochs. It models buddy page ownership, futex wait and wake,
ready-queue dispatch, and RCU advertisement and retirement. It compares
dynamic sleep-set reduction with an exhaustive reference and requires
counterexamples when wake delivery, RCU reclamation, or page ownership is
deliberately broken. The host replay also exercises the production run
queue, futex queue, RCU, and PMM in all 30 orders of its allocation and wake
scenario. These checks cover bounded, sequentially consistent interleavings.
[Dynamic partial-order reduction](https://doi.org/10.1145/1040305.1040315)

## QEMU benchmarks and clean build comparison

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
& scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-flight-qemu.py --fixtures build/handoff-test/flight-fixtures
$fixtures = @(Get-ChildItem build/handoff-test/flight-fixtures -File | ForEach-Object FullName)
$build = @(& scripts/image-rpi5.ps1 -Console header -DataVersion 6 -BuildOnly -KeepBuildFiles -TestBootFile $fixtures)
$image = ($build | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1).Substring(7)
python scripts/test-flight-qemu.py --image $image
python scripts/perf-bench.py $image
& scripts/test-reproducible.ps1
```

The benchmark uses a temporary disk overlay and loopback host echo peer.
It records fork syscall latency, first-touch page fault rate, copy
throughput, verified pipe and TCP echo throughput, and deferred v6 flush
latency after a positioned write. The JSON report includes individual
samples, medians, commit and build hashes, and the QEMU version. Add
`--baseline FILE.json` to compare against a previously saved report.

`SOURCE_DATE_EPOCH` sets FAT and ZIP timestamps. The default preserves
the original fixed FAT timestamp. The reproducibility check uses a pinned
toolchain and firmware inputs and compares two newly created source roots
with different paths, source mtimes, and cultures. It checks the Pi kernel
ELF, kernel binary, raw v5 disk image, boot ZIP, and user ELF, library and
symbol artifacts. [SOURCE_DATE_EPOCH specification](https://reproducible-builds.org/specs/source-date-epoch/)
