# Driver binding, PCIe, DMA and USB

## Device ownership

Drivers supply an ordered sequence of resource and device initialization steps. Earlier steps can acquire a clock or release a reset before later steps prepare DMA, interrupts and the device. Each step can undo a partially completed acquisition. Teardown runs in reverse. If a driver cannot prove a device or upstream interface is quiescent, the binding retains the failed step and its prerequisites and can retry teardown.

The QEMU NVMe adapter uses the lifecycle for PCI BAR ownership, DMA, SMMUv3, MSI-X and controller initialization. Its surprise-removal path avoids programming registers on an absent PCI function and releases the interrupt route and DMA domain before returning memory. The native fixture covers a partial probe failure, a retained shutdown, and a subsequent detach and reattach. The QEMU NVMe fixture checks live controller teardown and reattach with a second controller still operating.

## PCI and DMA

The ECAM scanner discovers firmware-described host bridges, tracks the PCI segment and bus range, and rolls back its bridge programming if a walk fails. The QEMU adapter checks that ECAM and the selected BAR aperture are mapped before using them. It preserves both halves of a 64-bit BAR and restores the original configuration if assignment fails. Tests cover two segments in a host fixture and a multilevel bridge topology in QEMU. The xHCI interrupt test separately exercises INTx, MSI and MSI-X through QEMU's interrupt controller and checks that device and IRQ resources are restored.

The DMA mapper translates only spans wholly within a declared window and checks the bus address width and alignment. A scatter-gather mapping can use coherent or uncached memory directly, invoke cache maintenance for cache-line-aligned noncoherent buffers, or use caller-owned bounce storage. The driver keeps the source pages pinned and owns both the source and bounce buffers until the device is quiescent. Copyback from bounce storage covers only the completed byte prefix. QEMU NVMe uses the mapper for its uncached DMA pool, and the Pi RP1 adapter shares the window and address checks. The host fixture covers the noncoherent and bounce paths. [DMA mapping guide](https://docs.kernel.org/core-api/dma-api.html)

| Profile | DMA policy |
| --- | --- |
| AArch64 QEMU with SMMUv3 enabled | Participating PCI drivers bind validated DMA regions to their requester. Other requesters remain blocked. Unbind invalidates the stream and its ASID before releasing pages. |
| AArch64 QEMU without active translation | The supported drivers use validated direct DMA windows backed by the uncached DMA pool. |
| Pi 5 RP1 | Direct DMA through validated live RP1/PCIe aperture registers. |
| x86_64 and RV64 reference guests | Existing direct mappings for their supported QEMU device paths. |

If the SMMUv3 driver cannot verify a controller transition or invalidation, it retains allocations and refuses new bindings. The SMMUv3 QEMU fixture checks mapped I/O, fault reporting for an unmapped request, cleanup, and continued I/O on another requester during revoke and reattach. [Arm SMMUv3 specification](https://documentation-service.arm.com/static/5f901081f86e16515cdc0919)

## USB

The xHCI storage and HID path supports two external USB2 hub tiers on a discovered storage path. It programs the full USB route and, when needed, uses the port of the upstream high-speed hub's transaction translator. The QEMU fixture runs storage and keyboard I/O through two hub tiers, keeps a pointer on the first tier, and removes and reattaches the keyboard during storage traffic. A composite host fixture validates simultaneous BOT and boot-keyboard interface descriptors and rejects duplicate active endpoint addresses. The direct SuperSpeed BOT path is covered by its separate QEMU regression. [Intel xHCI specification](https://cdrdv2-public.intel.com/625472/625472_xHCI_Rev1_2b.pdf)

Physical powered-hub operation and storage-device removal and rebind remain hardware acceptance work. USB3 hubs and simultaneous use of multiple class drivers on a single composite slot are outside the current driver path.

## Local verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-resources.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-usb.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
python scripts/test-qemu-platform.py pci smmu usb-irqs usb-hubs --root-image $image
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-usb-qemu.ps1 -Handoff -Storage -SuperSpeed -StorageImage $image
```

Set `$image` to an existing AArch64 FAT32 boot fixture. The QEMU checks use temporary NVMe disks and open the USB fixture read-only.
