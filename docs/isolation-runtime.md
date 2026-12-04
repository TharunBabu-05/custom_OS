# Resource control, virtualization, and host shares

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

## OurHV

On QEMU `virt` with `virtualization=on`, OurHV keeps up to four one-vCPU guests
on the boot CPU. An EL2 timer bounds each slice, and the VMM can run one guest
or visit its guests in round-robin order. Each guest has its own stage-2 tables,
register context, and emulated GICv2 distributor and CPU interface. The interrupt
model covers the virtual timer and the two virtual devices. FP/SIMD, hardware
debug, and PMU are outside the guest profile. `hvtest` runs the original built-in
guest probe, and `hvinfo` reports active VMs and pages. [Arm stage-2 translation](https://support.arm.com/documentation/102142/0100/Stage-2-translation) · [Arm monitor and debug controls](https://support.arm.com/documentation/ddi0595/2021-09/AArch64-Registers/MDCR-EL2--Monitor-Debug-Configuration-Register--EL2-?lang=en)

Privileged EL0 runners use `/dev/ourhv` and `UOS_IOCTL_HV` to allocate guest RAM
slots, read or write memory, get or set core registers, and dequeue VM exits.
Each VM has a 16-entry exit ring that reports overwritten records. The API allows
up to 12 RAM slots and 1,024 pages per guest, subject to available memory.
One modern virtio-mmio block device uses a disk image held open on `/data`.
One virtio-mmio console connects to a PTY. Guest device DMA uses checked
stage-2 RAM accesses. [Virtio specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)

`ourvm boot` loads a flat, freestanding guest image. `HVGUEST.BIN` is the nested
OurOS test profile with its own command loop and guest virtio drivers. It runs
`read`, `inc`, `irq`, `save`, and `quit`. `ourvm load` restores a saved guest.
Checkpoints hold core registers, the virtual clock and interrupt state, device
queue state, memory-slot metadata, and modified pages. Restore opens a fresh
PTY. The backing disk must still match its saved digest. Checkpoint size is
subject to the `/data` file-size limit.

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
