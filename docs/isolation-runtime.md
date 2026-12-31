# Resource control, virtualization, and host shares

The monitor can create separate writable boot overlays with
`overlaymount NAME`. Each `/ovl-NAME` has its own RAMFS upper and whiteouts.
Use that path as the root argument to `contain`. Lower files come from
the read-only boot partition.

## Resource groups

`uos_cgroup_create` puts the caller in a new resource group. The group inherits
the caller's previous group as its parent. Its page limit and periodic CPU quota
apply to the entire subtree's process memory and EL0 execution. Descendants inherit membership through fork,
namespace creation, spawn, pipelines, and threads. Exec keeps membership.
Create a group before launching children, and use `uos_cgroup_info` for current
and peak page charges, cumulative CPU time, throttled periods, and memory refusals.

Charges include process memory and page tables, including swapped pages. Shared
pages can count against more than one member's charge. The dispatcher checks
every ancestor before admitting a charge or selecting a slice. On SMP, the boot
CPU reserves each concurrent slice against the same ancestor quotas and returns
unused time at the end of the round. An exhausted group becomes eligible when
its next period provides enough budget. Time spent beyond a late timer deadline
is charged against subsequent periods.

### Controls and cgctl

`UOS_CGROUP_SET` and `UOS_CGROUP_GET` read or change one control of the
caller's own group (`struct uos_cgroup_control`):

| Control | Effect |
| --- | --- |
| `cpu.weight` (1–10000, default 100) | scales the fair-class share at every level of the tree |
| `memory.max` (pages) | a process touching past it is stopped (exit 125, out of memory); lowering it below current use is `EBUSY` |
| `memory.high` (pages, 0 none) | each fault above it reclaims a page within the group when swap is on, and counts an event |
| `pids.max` (0 none) | fork, spawn, pipeline stages and thread creation past it return `EAGAIN` |
| `io.weight` (1–10000, default 100) | weighted fair queueing of writeback (fsync); a group ahead in virtual time waits while another group that wrote in the last 50 ms is behind |

`pids.current`, `memory.current`, the `memory.high` event count, pid
refusals and completed writebacks are read-only. Only EUID 0 raises a
limit or a weight. Weights are relative, not exact: on one CPU, weights
300 and 100 gave 2.36× the CPU time (the fair class lets a waking task
start at most two quanta behind), and io.weight 400 and 100 gave 2.13×
the fsyncs, because each writer has only one request outstanding.

```text
cgctl [cpu.weight=N] [memory.max=PAGES] [memory.high=PAGES] [pids.max=N] [io.weight=N] [--] PROGRAM [ARGS...]
cgctl pids.max=4 /boot/CGCTL.ELF hold 8      # 2 started, 6 refused
```

`cgctl` creates a group for itself, applies the controls, runs the program
as its child and prints the group's counters; `burn`, `hold`, `alloc` and
`sync` are workloads for `scripts/test-cgroup-qemu.py`.

## Syscall filters

`uos_filter_restrict` extends `UOS_SYS_POLICY_RESTRICT` with one rule per syscall.
A zero entry keeps the existing rule. A positive error number returns its negated
value before the syscall runs. `UOS_FILTER_KILL` terminates the process with
`SIGSYS`, including its threads. An installed denial can be kept or strengthened
to kill. The kernel validates the entire filter before applying any changes. Processes inherit
their filters through fork and spawn and keep them across exec. Worker fast paths
send filtered calls to the boot CPU without executing them.

Run the checks from the EL0 shell.

```text
run /boot/GOVCHK.ELF groups
run /boot/GOVCHK.ELF filter
```

## Capability sandbox

A process can confine itself, in the manner of OpenBSD's pledge and
unveil, before running a program it does not trust:

```text
sandbox [-p PROMISES] [-u PATH:RIGHTS]... /PROGRAM.ELF [ARGS...]
/boot/SANDBOX.ELF -p stdio,rpath,wpath,cpath -u /tmp:rwc -u /boot/ESCCHK.ELF:rx /boot/ESCCHK.ELF
```

**Unveil.** `uos_unveil(path, rights)` (`UOS_POLICY_RESTRICT` with
`UOS_POLICY_UNVEIL`) adds an entry with rights `r` read, `w` write,
`c` create/remove/rename and `x` exec; `uos_unveil_lock()` ends changes.
Once a list exists, every path argument is resolved first, with `..`,
the namespace root and symbolic links applied, and must fall below an
entry whose rights cover the call; the longest matching entry wins.
Everything else returns EACCES and writes an `unveil` audit record.
The check covers open, stat, readdir, chdir, statfs, file hashes, mkdir,
remove, replace, copy, rename, publish, numbered opens and watches,
environment profiles, release files and exec, and stream redirection.
`UOS_SYS_VFS_CONTROL` (links, mounts, root changes) is refused outright.
Children share the list by reference and always get it locked; a change
copies it first. At most `UOS_UNVEIL_MAX` (16) entries.

**Pledge.** `uos_pledge(promises, at_exec)` in `user/runtime/pledge.c`
turns promise groups (`stdio rpath wpath cpath inet proc exec ipc vm tty
id env`) into a syscall filter: calls outside the granted groups return
EACCES and are audited as `syscall-filter`. With `at_exec` the filter is
stored with `UOS_POLICY_FILTER_EXEC` and merged into the process at its
next exec, so `sandbox` itself can still start the program. Missing
`inet`, `proc`/`exec`, the write groups or `ipc` also drop the matching
permission bits at once, so numbered descriptors cannot reach around the
filter. Filters only tighten, and children inherit them.

`scripts/test-sandbox-qemu.py` runs `ESCCHK.ELF` both ways. Unsandboxed,
19 filesystem reaches succeed, including planting a link from `/tmp` to
`/boot`. Sandboxed, work inside `/tmp` succeeds and 24 attempts are
refused: reads outside, `..` walks, following and creating links, stat,
readdir, statfs, chdir, numbered and watch descriptors, copies and
renames out, writing its own image, spawn, fork, exec, UDP, TCP, ports,
environment changes and unveil after lock. The audit log gains `unveil`
and `syscall-filter` records and its chain still verifies.

## Container images

`cimage` builds an image from a recipe and `contain run` starts
containers from it (task 611).

```text
# /boot/RECIPE.TXT
COPY /boot/CBOX.ELF /bin/cbox.elf
WRITE /etc/motd from the image
ENTRY /bin/cbox.elf
LIMIT 256 100000
PLEDGE stdio,rpath,wpath,cpath,proc

/boot/CIMAGE.ELF build /boot/RECIPE.TXT demo     # image demo id=4a7176a0... layers=2
/boot/CONTAIN.ELF run --pages 128 demo alpha
```

Every `COPY` or `WRITE` is a layer stored once under
`/data/images/layers/ID`, where ID is the first 96 bits of the SHA-256 of
the layer's file list with each file's SHA-256. `FROM IMAGE` starts from
another image's layers and settings, so images share layers. The manifest
`/data/images/NAME.img` lists the layers, `ENTRY`, `LIMIT` (pages and CPU
microseconds per 100 ms), `PLEDGE` and `UNVEIL` lines, and the image ID,
the SHA-256 of all of that; nothing depends on time, so the same recipe
always gives the same IDs. `NAME.root` is the merged root: an OurFS v7
snapshot of the first layer with later layers' files reflinked over it.

`contain run [--pages N] [--cpu US] IMAGE NAME [ARGS...]` snapshots the
merged root to `/data/containers/NAME`, so containers from one image share
blocks but not changes, then starts the entry with `ARGS` appended in new
PID, mount and network namespaces, in its own resource group (the image's
`LIMIT` unless overridden), with `CONTAINER=NAME`, the image's `UNVEIL`
entries and its `PLEDGE` for the entry. The `proc` promise group includes
reading one's own resource group.

`scripts/test-container-qemu.py` builds `demo` twice with the same ID,
which it also computes from the same inputs, builds `demo2` `FROM demo`
reusing both layers, runs two containers at once (each PID 1, with a
private root, no outside paths, no networking and limits of 128 and 384
pages), and shows a 2 MiB memory hog stopped under 96 pages but finishing
under 1,024.

## Runtime security monitor

The kernel watches for attack patterns (task 597): tracepoints for exec,
file access, privilege changes and network connections, plus process
creation, sandbox denials, logins and debugger calls, feed the rules in
[lib/secmon.c](../lib/secmon.c). An alert becomes an `alert` record in
the audit log (argument: rule | detail << 8), and the monitor command
`secmon` prints the counters; `secmon alerts` also lists the last eight,
and `secmon off` / `secmon on` switch it. It is on by default.

| Rule | Fires when |
| --- | --- |
| net-shell | a shell (SHELL, ULUA, FORTH, UMUX) starts under a process holding a network socket, other than the SSH server |
| tmp-exec | a program runs from `/tmp` |
| priv-escalation | a UID change is refused, or a non-root process takes UID 0 |
| accounts-read | a non-root process, or a network service, touches `/data/.passwd` |
| boot-write | a non-root process, or a network service, writes or creates under `/boot` |
| audit-tamper | anything writes, renames or removes `/data/.audit` |
| foreign-debug | a debugger call names a process that is not the caller's debug child |
| port-scan | one process connects to 8 different ports within 2 s |
| fork-bomb | process creation by one process is refused for capacity 5 times within 1 s |
| low-port | a non-root process listens on a port below 1024 |
| sandbox-probe | one process gets 5 unveil or syscall-filter refusals within 1 s |
| login-guess | 3 failed logins within 30 s |

The four new tracepoints are flight kinds `exec`, `file`, `priv` and
`net`, so tracing scripts can count them too (`trace run exec count by
code`). Only file calls whose path could name `/boot`, the account file
or the audit log are resolved for the monitor. `tests/secmon_host.c`
checks the rules against twelve attacks and 2,000 rounds of ordinary work;
`scripts/test-secmon-qemu.py` runs `SECATK.ELF`'s twelve attacks in QEMU,
after ordinary work that must raise no alert, and checks the audit log;
the kernel soak fails if the monitor raises any alert.

## OurHV

### Managed profiles and portable checkpoints

Place a profile on a mounted volume and name it on the command line.
Hardware version 1 uses a nested AArch64 kernel, one to four vCPUs,
8,192 to 16,384 RAM pages, and an immutable FAT boot-volume base.
The network mode is `off` or `nat`. NAT includes a VirtIO entropy device
backed by the host RNG.

```text
ourhv 1 1 8192 nat /boot/KERNEL.ELF /boot/NESTED.IMG /data/nested.ov
```

Run `ourvm profile /boot/GUEST.CFG /data/nested.cp` to open its monitor.
Ctrl+] writes the checkpoint between vCPU runs, and Ctrl+X closes the
guest console. `ourvm group FIRST WEIGHT SECOND WEIGHT` schedules two
profiles within a shared 2 ms execution budget per round. Weights are
1?16. The first guest owns the terminal. The controller reports granted
microseconds per guest on exit. Group admission reserves configured
pages, vCPUs and device slots, which are released when a VM is destroyed.

Overlays store up to 8,192 changed sectors in a sorted sparse index.
Memory grows with the number of changed sectors. Flush publishes a
complete replacement, and a reopen validates the overlay and immutable
base hashes. The loader accepts legacy overlays and checkpoint versions
1 through 6. Version 5 includes the entropy device state when present.
A guest configured for three or four vCPUs writes version 6, which also
preserves each extra CPU's registers, pending SGIs, timer and FP/SIMD state.

`ourvm export /data/bundle CHECKPOINT BASE OVERLAY` copies the three files
to a new directory, validates them against the checkpoint, and writes
a completion marker after syncing the payloads. Restore refuses a
directory left incomplete by an interruption. Copy it to the destination's checked
OurFS volume and start it with `ourvm portable /data/bundle`. Portable
disk checkpoints require an overlay. Re-establish network connectivity
after moving a VM so the destination NAT can learn its addresses.
Existing external connections need to reconnect.

On QEMU `virt` with `virtualization=on`, OurHV keeps up to four guests with up to
four virtual CPUs each. The default guest has two vCPUs. Use `ourvm --cpus=4`
before `boot` or `kernel` to configure four. When secondary host cores are online
in EL2 (`smpstart` and `smpirq on`), OurHV dispatches guest vCPUs or multiple runnable
guests concurrently onto secondary host cores (`HV_RUN` and `HV_ROUND`), while
keeping host device I/O, VFS/file operations, and guest state updates synchronized
on the boot CPU; when secondary EL2 workers are offline, guest vCPUs fall back
to taking turns on the boot CPU. Each secondary starts
through PSCI `CPU_ON` over HVC and has its own MPIDR, register context, timer,
and banked GIC CPU interface. The vCPUs share stage-2 tables and can send
targeted GICv2 software interrupts. VirtIO device interrupts target vCPU 0.
An EL2 timer bounds each vCPU slice and can return control at a known guest
virtual timer deadline. The guest can shut down the VM through PSCI
`SYSTEM_OFF`. Each guest vCPU has its own FP/SIMD state. Hardware debug
and PMU stay under host control. `hvtest` runs the original built-in
guest probe, and `hvinfo` reports active VMs and pages. [Arm PSCI specification](https://documentation-service.arm.com/static/6703a8b8d7e4b739d817e10d) · [Arm stage-2 translation](https://support.arm.com/documentation/102142/0100/Stage-2-translation) · [Arm monitor and debug controls](https://support.arm.com/documentation/ddi0595/2021-09/AArch64-Registers/MDCR-EL2--Monitor-Debug-Configuration-Register--EL2-?lang=en)

Privileged EL0 runners use `/dev/ourhv` and `UOS_IOCTL_HV` to allocate guest RAM
slots, read or write memory, get or set core registers, and dequeue VM exits.
Each VM has a 16-entry exit ring that reports overwritten records. The API allows
up to 12 RAM slots and 16,384 pages per guest, subject to available memory.
The VMM can request a guest FDT in writable guest RAM with memory, CPU,
PSCI, GICv2, timer, and VirtIO block and console nodes.
One modern virtio-mmio block device uses a disk image held open on `/data`.
One virtio-mmio console connects to a PTY. Guest device DMA uses checked
stage-2 RAM accesses. [Virtio specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)

`ourvm boot` loads a flat, freestanding guest image. `HVGUEST.BIN` is the nested
OurOS test profile with its own command loop and guest virtio drivers. It runs
`read`, `inc`, `irq`, `smp`, `save`, and `quit`. `smp` starts the second vCPU,
checks affinity and SGI delivery, and powers it off. `hold` leaves that vCPU
waiting for an SGI, and `release` sends it. `ourvm load` restores a saved
guest. Version 4 checkpoints record the guest's RAM and vCPU limits, attached
devices, disk size, and SHA-256 digests of the read-only base and the visible
disk. `ourvm inspect /data/guest.cp` verifies these fields and the device queues
before any guest code runs. Two-vCPU guests write version 4 or 5.
Checkpoints hold core registers, the virtual clock and banked interrupt state, device
queue state, memory-slot metadata, and modified pages. Version 3 also saves
live FPCR, FPSR and Q0–Q31 on each vCPU that used FP/SIMD, along with the
VirtIO-net queues and in-flight RX and TX frames. Restore opens a fresh
PTY. The backing disk must still match its saved digest. Checkpoint size is
subject to the `/data` file-size limit.

`ourvm --limits PAGES VCPUS DEVICES boot GUEST.BIN` sets the maximum mapped
4 KiB pages, vCPU count (one to four), and the maximum number of attached
devices. The built-in console counts toward the device limit. Disk attachment
and network enablement use the remaining slots.

`ourvm boot-overlay /boot/HVGUEST.BIN /data/base.img /data/guest.ov` opens the
base read-only. Each VM uses its own overlay, and a guest can write up to
256 distinct sectors. VirtIO FLUSH publishes a checksummed overlay on `/data`.
Reopening validates the base and overlay before reading from either. Writes
that did not reach FLUSH can be lost when the VM is destroyed or power is cut.
Use a different overlay path to start with a fresh disk view.

The VMM can exchange Ethernet frames with the guest, link two guests it owns
through an isolated two-port virtual link, or attach guests to the host uplink
NAT/router over `qnet` (`HV_NET_ENABLE` mode `2`, or `ourvm --nat`). On the
NAT subnet (`10.77.0.10+slot/24`, gateway `10.77.0.1`), OurHV serves DHCPv4,
gateway ARP/ICMP echo, guest-to-guest L3 forwarding, and ICMP/UDP/TCP NAPT
over the active `virtio-net` uplink while preserving snapshot compatibility
for uplink-attached guests. VirtIO queue completion raises a virtual GIC
interrupt. When a receiver is busy or still initializing its VirtIO RX queue,
the pending link frame remains in the sender's TX buffer. Restore leaves
external links detached; the VMM can reconnect a restored guest to a peer or
uplink. `hvinfo` reports cumulative `smp_rounds`, `pairs`, `worker_slices`,
and active `nat_flows`. `scripts/test-ourhv-qemu.py` verifies true concurrent
SMP execution (`ourvm smpcheck`), host uplink NAT (`ourvm natcheck`),
guest-to-guest routing (`ourvm natpeercheck`), and EL2 teardown.

`ourvm kernelcheck /boot/KERNEL.ELF` also boots the standard AArch64 QEMU
`virt` ELF and issues a monitor command through the polling PL011 and VMM's
PTY. Use `ourvm kernel /boot/KERNEL.ELF` for an interactive monitor. Ctrl+X
closes the guest. Pass a disk image as the next argument to attach nested
VirtIO block media and start the guest shell. A contiguous image file on the host's read-only `/boot`
can supply the guest with a FAT32 boot partition and a data partition. The
guest sees a read-only block device. The existing small writable images
backed by host `/data` are also supported. The nested boot regression runs
`HELLO.ELF` and reads the guest's own v7 `/data` from the nested EL0 shell.

The VMM can request page deduplication for two of its guests or for two eligible
EL0 address spaces. These scans match pages by SHA-256 and byte comparison.
A write gives the writer a private copy. Scans run on demand on the boot CPU.

The QEMU regression script creates a temporary copy-on-write disk, verifies
these interfaces, and reopens a saved guest after an outer-VM restart.

```powershell
Set-ExecutionPolicy -Scope Process Bypass -Force
& scripts/build.ps1 -Target handoff-test -KeepBuildFiles
$result = @(& scripts/image-rpi5.ps1 -Console header -DataVersion 5 -BuildOnly -KeepBuildFiles -OurHVGuest)
$image = ($result | Where-Object { $_ -like 'IMAGE: *' } | Select-Object -Last 1).Substring(7)
python scripts/test-ourhv-qemu.py $image
```

On QEMU RV64 with `h=true`, `/dev/ourhv` provides the same `UOS_IOCTL_HV`
userland VMM surface (`RVHV.ELF`) backed by PMM Sv39x4 stage-2 tables, concurrent
multi-hart vCPU/VM dispatch across physical harts (`hart 0` and `hart 1`), SBI
hypercalls (`HSM`, `IPI`, `TIME`, `DBCN`, `SRST`), and hardware `VU`-mode (`EL0`)
guests under guest stage-1 `vsatp` translation ([riscv64.md](riscv64.md)).

## Virtio-9P

OurOS mounts a VirtFS export read-only at `/mnt/host`. The driver negotiates
modern virtio PCI or MMIO and 9P2000.L. Regular files and directories are visible from
the monitor and the EL0 shell. Reopen a file to observe host changes, including
changes to its size. Device nodes and symbolic links are outside this mount
profile. QEMU binaries built with VirtFS can pass a Windows folder from a Linux
or WSL environment using its Linux path. [QEMU invocation](https://www.qemu.org/docs/master/system/invocation.html) · [Virtio specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)

```bash
qemu-system-aarch64 -M virt-9.2,virtualization=on,secure=off -cpu cortex-a76 \
  -m 128 -display none -monitor none -serial stdio -net none \
  -kernel build/handoff-test/kernel.bin -append ouros.startup=monitor \
  -global virtio-mmio.force-legacy=false \
  -virtfs local,path=/path/to/share,security_model=none,readonly=on,mount_tag=hostshare
```

```text
9pmount hostshare
ls /mnt/host
```
