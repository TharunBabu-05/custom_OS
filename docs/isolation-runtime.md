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

On QEMU `virt` with `virtualization=on`, the boot CPU retains the OurHV monitor
at EL2. The `hvtest` monitor command boots a built-in single-CPU EL1 guest
with separate stage-2 code and data pages. The guest initializes its stack,
uses an emulated board register, and reports progress with HVC. An unmapped IPA
ends the probe and returns control to the original kernel. The guest image is a
freestanding diagnostic with its own entry point and memory. [Arm stage-2 translation](https://support.arm.com/documentation/102142/0100/Stage-2-translation)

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
