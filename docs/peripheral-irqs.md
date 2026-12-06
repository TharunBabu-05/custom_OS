# Phase 2 peripheral interrupts

The GICv2 dispatcher can route up to four registered shared peripheral
interrupts (SPIs). A device callback clears its level in IRQ context before
the dispatcher writes the original acknowledge token to EOIR. Each source
can queue eight callbacks for the kernel monitor to service in round-robin
order outside IRQ context. The IRQ path uses fixed storage and bounded work.
The existing 100 Hz physical timer on PPI30 still schedules EL0.

The dispatcher masks a registered line if the device fails to clear it or
its deferred queue fills. `irqinfo` reports `peripheral_received`, `deferred`,
`overflow` and `stuck`. An unexpected maskable line is disabled and counted
separately. An unmaskable source or controller error stops IRQ delivery.

The monitor command `irqtest` temporarily claims an idle line and raises a
one-shot event. The Pi 5 uses BCM system timer compare channel 3, INTID 99.
QEMU `virt` uses the PL031 alarm, INTID 34. In both cases OurOS validates the
device-tree route before accessing registers. The command restores the saved
compare register, priority and CPU target when it releases the line.
[GICv2 programming reference](https://arm-software.github.io/CMSIS_5/Core_A/html/structGICDistributor__Type.html) · [BCM system timer driver](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/clocksource/bcm2835_timer.c) · [QEMU virt board](https://qemu.googlesource.com/qemu/+/25fef09ce17ac1ae22638a0b57d97c2bd5cd7d83/hw/arm/virt.c)

## Secondary CPU routing

With the timer running, use `smpstart`, `smpirq on` and `smpinfo` to
identify the secondary CPUs. `smpirqtest e 0x100` sends the software test
edge to the selected Pi CPU. `smpirqtest l 0x200` routes the BCM timer
compare to another CPU. QEMU uses affinities `0x1` through `0x3` and the
PL031 alarm for the level probe.

The boot CPU reserves the source, changes its target and checks register
readback. The selected worker acknowledges the source before sending the
original token to EOIR. A failed acknowledgement masks the source. Teardown
masks delivery, waits for a worker SGI barrier, then restores the saved
priority, target and edge configuration. A successful probe reports one
worker delivery, zero errors and a positive boot timer delta. The Pi header
UART, xHCI and GEM paths keep their current CPU ownership.

## PL011 receive affinity

On QEMU virt and the Pi 5 dedicated debug UART profile, `uartirq on` enables
interrupt-driven serial receive on the boot CPU. With secondary SGIs enabled,
`uartirq cpu 0xAFFINITY` can move the live receive route between CPUs.
`uartirq status` shows the current route and reports deliveries and errors
on a worker. `uartirq off` returns the console to polling.
The Pi debug profile checks the BCM2712 UART node, peripheral address and
level-triggered INTID 153 in the device tree before claiming the line.
The RP1 header UART uses a different interrupt path and remains polling.

One CPU drains the PL011 FIFO and publishes bytes into the receive ring.
The boot CPU consumes them for the kernel monitor or EL0 shell. A FIFO
error or queue overflow signals the reader to discard the damaged line.
The recurring interrupt handler drains a bounded number of bytes per
interrupt. `uartinfo` shows total and worker interrupts, queue depth, and
bytes dropped during a reported receive gap.

Before parking or stopping the owning CPU, disabling secondary routing,
or stopping the timer, the kernel disables the receive source and restores
polling after the worker finishes handling any in-flight interrupt.
The four-core QEMU suite exercises worker-to-worker and worker-to-boot
switches, break recovery, and resource restoration with both cache profiles.
The Pi debug connector still needs a physical run.

## xHCI controller interrupt probe

On four-core QEMU virt, `usbtest irq 0xAFFINITY` routes the emulator's
xHCI PCI INTx pin to a selected secondary CPU. The probe validates the
GIC parent, trigger, PCI slot and pin against the virt interrupt map.
It requires a halted controller, an unused INTx line and a free worker
interrupt slot. [QEMU virt PCI interrupt map](https://gitlab.com/qemu-project/qemu/-/raw/v9.2.0/hw/arm/virt.c) · [QEMU xHCI PCI interrupt model](https://gitlab.com/qemu-project/qemu/-/raw/v9.2.0/hw/usb/hcd-xhci-pci.c)

The boot CPU publishes four No-op commands individually. The worker
clears and verifies the xHCI event status and interrupter pending bits
before GIC EOI. The boot CPU then validates the matching completion and
advances the event ring. The test disables the controller's interrupt
gate and verifies halt before restoring the GIC route, PCI configuration
and DMA allocation. Unverified halt or routing retains the relevant
claims.

The QEMU worker IRQ test keeps UART RX on one secondary and tries to
claim that worker first. After verified rollback it runs the xHCI
test on a different secondary and compares resource and page counts.
Host tests model missing and stuck acknowledgements. The MSI-X drain probe
below exercises worker ownership of the event ring on QEMU.

## QEMU xHCI MSI-X delivery

`usbtest msix 0xAFFINITY` uses the same xHCI completions and worker
acknowledgment as the INTx probe. It validates the PCI MSI map, the GICv2m
frame and its SPI range, and the endpoint's MSI-X table and pending array.
The probe holds INTx disabled, programs vector 0, and routes the MSI-X
doorbell to edge-triggered INTID 80 on the selected worker.
[QEMU xHCI MSI-X model](https://raw.githubusercontent.com/qemu/qemu/v9.2.0/hw/usb/hcd-xhci-pci.c) · [Arm GICv2m registers](https://documentation-service.arm.com/static/6870cb719f5181111629af04#page=98)

The worker acknowledges four messages and the boot CPU validates their
command completions. The MSI-X handler checks Event Handler Busy because
the emulator can clear the interrupt pending bit when it sends the message.
[QEMU xHCI event model](https://raw.githubusercontent.com/qemu/qemu/v9.2.0/hw/usb/hcd-xhci.c)

When halt is verified, the probe disables MSI-X,
restores vector 0, verifies that its pending array is clear, and restores
the GIC route and PCI configuration before releasing DMA memory. The test
also tries the worker already handling UART input and checks that the
conflict leaves resource and page counts consistent.

The QEMU probe exercises the PCI MSI-X transport through GICv2m. RP1 uses
the BCM2712 MIP, whose live delivery and GEM acknowledgment need separate
Pi verification.

## QEMU xHCI worker event-ring drain

`usbtest drain 0xAFFINITY` runs 260 No-op commands against an empty QEMU
xHCI controller through the MSI-X route. The boot CPU submits one command
and waits for the worker before reusing the ring. The selected worker checks
the event cycle, completion type, success code and exact command pointer.
It acknowledges the event, writes the event-ring dequeue pointer, and
verifies the pointer before publishing completion. The command and event
rings each wrap once, exercising their separate cycle states.
[xHCI ring and dequeue rules](https://cdrdv2-public.intel.com/625472/625472_xHCI_Rev1_2b.pdf)

The QEMU suite checks a UART route conflict, all 260 interrupts, both
wraps, controller halt and restored PCI, IRQ and DMA claims. The host model
refuses attached devices, unsolicited completions, stale cycle bits, wrong
command pointers and unsuccessful dequeue writes.

## QEMU USB storage worker check

With QEMU USB storage mounted and secondary SGIs enabled, `usbcheck worker
0x2` runs the existing read-only storage check through MSI-X. The worker
copies completion TRBs into a bounded queue and advances the hardware event
ring. The boot CPU consumes the copies and matches command and transfer
completions, including USB mass-storage BOT responses. Each check reads
sector zero before and after 300 descriptor and No-op pairs. Teardown restores
the PCI configuration and interrupt route. The mounted disk resumes polling
after the queue and ring cursors agree.

The `-Storage -WorkerStorage` cases of `scripts/test-usb-qemu.ps1` check two
worker affinities, route refusal, ring wrap, restored IRQ and page claims,
and a subsequent polled 512-sector read. The suite also verifies the whole
disk image hash. This mode is scoped to QEMU virt. RP1 storage uses polling.

## RP1 MSI doorbell window

`rp1msiinfo` reports whether the doorbell has an exact inbound BAR, an
overlapping decode, or an unused extended BAR. A BAR must have all four
address and remap registers clear to qualify as unused. The scan includes
the bridge's built-in MSI decoder. [BCM2712 bridge register reference](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/pci/controller/pcie-brcmstb.c)

The opt-in `rp1msiinfo window` test requires the DT doorbell range, a
verified live DMA window and a directly attached RP1 with both MSI modes
disabled. It claims the bridge for the duration of the test, verifies a
temporary 4 KiB mapping, disables its PCI decode and restores the four
registers. If rollback cannot be verified, the claim stays held until
reboot. The test verifies the register values. Actual interrupt delivery
requires MSI-X vector setup and a device interrupt source.

Host tests cover conflicting windows, MSI ownership, active DMA BAR
preservation and failure at every write. QEMU verifies that the monitor
commands refuse on virt.

## RP1 endpoint discovery on an unnumbered bus

The [Pi capture](../proofs/pi5-rp1-gpio-2026-11-22.txt) shows an active link
with all three bus fields clear. `rp1msiinfo bus` can temporarily assign bus
1 to a verified RP1 root port in that state. It preserves the secondary
latency byte, reads function 0, and verifies the saved selector and bus
register before returning. The endpoint's peripheral BAR must translate to
the running UART address. Existing valid firmware numbering is reused.
[BCM PCIe configuration access](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/pci/controller/pcie-brcmstb.c) · [PCI bridge bus fields](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/linux/pci_regs.h)

Both `rp1msiinfo bus` and `rp1msiinfo window` can use the temporary bus.
The renumbering path requires the RP1 peripheral MMIO claims to be free
apart from the UART and checks that both xHCI controllers, GEM and the DMA
engine are idle. A fresh monitor session before `storageinit` allows those
checks to run. If bus restoration is unverified, both the bridge and
peripheral claims stay held until reboot. A synchronous external abort
from a guarded load is reported as a failed read so cleanup can run.

Host tests exercise these transactions, including partial writes, failed
readbacks, link loss and an endpoint BAR mismatch. Pi execution of the
temporary numbering and live device interrupt delivery still need hardware
verification.

## Masked GEM MSI-X vector probe

`rp1msiinfo vector` verifies the GEM vector's table entry with both PCI MSI
modes disabled. It derives the message address, data and expected GIC INTID
from the RP1 and MIP routes. The command checks the full BAR0 span against
the live PCIe windows and the DT aperture, and cross-checks BAR1 against the
running UART. [RP1 vector routing](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/mfd/rp1.c) · [MIP message format](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/irqchip/irq-bcm2712-mip.c)

The boot CPU uses a temporary Device-nGnRnE mapping for BAR0 and owns the
bridge, BAR0 and GEM claims while testing. The probe checks the selected
pending bit, masks the vector, verifies all message words, then restores
the original message before restoring the vector mask. A failed rollback
retains the claims until reboot. The command does not enable MSI delivery.
[MSI-X table format](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/linux/pci_regs.h)

The host fixture checks vector bounds, pending bits, writes that take effect
despite reporting failure, and failed readbacks. QEMU verifies the
temporary MMIO mapping by reading GIC identification through it and checking
that the alias is unmapped after return. The Pi vector probe and live interrupt
delivery still need hardware verification.

## Verify on the Raspberry Pi 5

Apply the boot package to the existing header-UART installation with the
Windows updater. From a fresh serial shell, run these commands one at a time.
[Windows update and rollback](boot-updates-tharun_verified.md)

```text
exit
irqinfo
irqtest
irqtest
irqinfo
timertest
cat /boot/CONFIG.TXT
datacheck
appshell
run /boot/BUSY.ELF
run /boot/DF.ELF
exit
```

Both probes should report `BCM system timer compare 3 intid=99 received=1
deferred=1`, a positive `timer_delta` and the peripheral PASS line. After two
probes, `irqinfo` should show `peripheral_received=2 deferred=2 overflow=0
stuck=0`, a running timer and `fault=no`. The remaining commands exercise
timer context preservation, FAT reads, mounted snapshot verification, EL0
preemption and shell cleanup. `datacheck` should match the mounted generation.

The Pi 5 passed on 2026-11-22. Both runs delivered INTID 99 and each deferred
callback completed while the architectural timer advanced five ticks. The
timer context check passed, the EL0 shell recorded four preemptions and both
children exited with code 0. `/boot/CONFIG.TXT` was readable and `/data`
generation 14 matched its valid bank. COM3 was initially silent. The
successful capture begins at the running shell after the power cycle.
[Pi serial capture](../proofs/pi5-peripheral-irqs-2026-11-22.txt)

## Host checks

On QEMU, `nvmetest msix auto` assigns the new MSI-X route to the next
available secondary CPU with SGIs enabled. Repeating the test after each
route closes distributes acknowledgements across all three workers. A route
keeps its target until close and drops the binding only after the source is
masked and a worker acknowledgement barrier has completed.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-gic.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -PeripheralIrq
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-irq-qemu.ps1 -Handoff
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -MemoryPressure
```

The native model covers ownership and adjacent register preservation,
claim rollback, raw EOIR, unexpected source masking, stuck sources and
queue overflow. On Cortex-A53/EL1 and Cortex-A76/EL2, QEMU delivered one
PL031 alarm and one deferred callback on each of two consecutive runs.
The timer stayed active and preempted EL0. UART commands, FAT reads and
snapshot verification passed, and each disk retained its original SHA-256.
The timer stop/restart and exception regression passed with virtualization
off and on. Phase 1 memory pressure also passed on both QEMU profiles.

## Boot update

The package includes Phase 2 on top of commit `a2358ac` and the preceding
working-tree phases. `scripts/package-rpi5-update.ps1` built and verified
`build/rpi5-header/OurOS-Pi5-header-boot-update.zip`. The updater regression
passed preview, apply, repeat and rollback. Previewing against the Phase 1
boot files selected only `OUROS.IMG`.

On 2026-11-22 Windows found the Phase 1 kernel on the SanDisk boot volume.
The updater backed it up and verified the Phase 2 kernel on the drive.
The boot-file inventory showed a change to `OUROS.IMG` only. The rollback
copy is under `backups/pi5-boot-20261122-001636-341cc1b3`.

| File | SHA-256 |
| --- | --- |
| `OurOS-Pi5-header-boot-update.zip` | `7d5254a6fcee687d5a95706a2b65a955963d1692360a754b0ca6b99f924a6a96` |
| `OUROS.IMG` | `84eda78b939a0bc54fe82745ae27580cb9bd836308615b83b064fb65a52645d9` |
