# QEMU platform discovery and bus drivers

Build the same AArch64 kernel for the direct FDT and UEFI paths, then run the QEMU checks.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
python scripts/test-qemu-platform.py
```

The UEFI test builds `build/uefi/esp/EFI/BOOT/BOOTAA64.EFI` and boots it with EDK II. The loader validates the RSDP and root/child table checksums. It reads MADT, FADT and MCFG along with GTDT and SPCR when present. It translates the discovered QEMU GICv2 topology into the kernel's existing boot metadata and reserves the firmware's ACPI and runtime ranges. The monitor command `acpiinfo` identifies this boot path.

On the direct FDT path, `pciscan bars` inventories endpoints through PCIe bridges, probes disabled BARs, and reports MSI-X capabilities. Automatic MMIO assignment uses the low non-prefetchable aperture of the QEMU host bridge. The allocator uses segment zero, reserves a 16 MiB window for each new root-port subtree, and dedicates a 1 MiB region inside it to each downstream bus. MSI-X allocates a free GICv2m SPI for the selected worker. With workers started and SGIs enabled, `nvmetest msix 0x1` tests interrupt delivery and teardown.

On the FDT profile with `-machine virt,iommu=smmuv3`, `smmu on` enables default-abort Stage-1 translation for PCI requesters. The NVMe and PCI VirtIO RNG drivers register only their owned DMA pages. `nvmetest smmu` verifies a normal transfer and confirms an SMMU event for an unmapped destination while checking the entire guard page. `rngpcitest` verifies a VirtIO PCI queue using its own domain. The current profile uses identity IOVAs for driver-owned DMA pages and keeps MSI-X testing on the profile without an IOMMU.

With modern VirtIO-MMIO, `rngtest` exercises the kernel entropy provider. `balloon on` attaches to the VirtIO balloon and `balloon info` reports acknowledged page counts. The harness asks QEMU to reserve 8 MiB and return it to the guest. Host RSS reduction depends on host discard support.

`cpuidle` reports cumulative active, WFI, event-wait and CPU_SUSPEND time and entries per CPU. The secondary CPUs can enter WFI with a verified SGI route and still wake for an EL0 dispatch. On QEMU builds (`build.ps1 -IdleStates auto`, task 584) an idle governor chooses between WFI and PSCI `CPU_SUSPEND` standby (power state 0, so no context is lost) by how long the CPU expects to stay idle: its next timer event, capped by a running average of its recent idle periods, against a 1 ms target residency. `CPU_SUSPEND` is used once `smpstart` finds it in the firmware's PSCI features; a refused call turns it off. QEMU implements the standby state as WFI, so the test (`scripts/test-idle-states-qemu.py`) checks the governor's choices and residency: an idle four-CPU guest spends at least 90 % of a 10 s window in `CPU_SUSPEND`. Pi images keep WFI until a Pi 5 capture exists. The multicore dispatcher uses an exponentially decayed busy fraction and runnable queue weights. Pinned CPUs and EDF priorities remain binding.
