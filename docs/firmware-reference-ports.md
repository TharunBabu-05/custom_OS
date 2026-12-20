# EFI verification and physical reference ports

Tasks 316–317 qualify the existing x86_64 and AArch64 EFI boot paths. Tasks 318–320 require separate physical captures. Keep each capture with the exact kernel build stamp, firmware revision, unit model and board revision, boot medium and image SHA-256, and the UART transcript from cold boot through shutdown or reboot.

## Verify on QEMU

From the repository root, use the Windows toolchain and an AArch64 FAT32 fixture image containing `SHELL.ELF` and `HELLO.ELF` under its boot partition.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-fdt.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-x86_64.ps1 -Test
python scripts/test-qemu-platform.py uefi --root-image $aarch64Fixture
python scripts/test-qemu-platform.py uefi-pc
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-riscv64.ps1 -Test
```

Set `$aarch64Fixture` to the path of your fixture before running the AArch64 EFI test. The Windows workflow supplies its verified shared disk image. The AArch64 application is built at `build/uefi/esp/EFI/BOOT/BOOTAA64.EFI`. The x86_64 build embeds `EFI/BOOT/BOOTX64.EFI` in `build/x86_64-virt/OurOS-QEMU-x86_64-root.img`. Both EFI applications record the final memory map and the firmware's device path. The path identifies the firmware boot device independently of the kernel's subsequent disk binding. The AArch64 check also proves that a missing ACPI RSDP produces a diagnostic on the firmware console.

On x86_64, OVMF's i440FX and Q35 fixtures exercise the same loader with different table sets. Both describe the CPUs, local APIC, I/O APIC and PM1 control. Q35 additionally advertises its ECAM window and reset register. The host fixtures exercise an SPCR UART description, multiple PCI segments, an interrupt-source override, a duplicate APIC ID and an overlapping MCFG allocation. The kernel uses MADT for xAPIC startup targets and the COM1 interrupt route. ECAM, SPCR and FADT power registers are inventory for now. PCI device drivers still use the existing bus-zero PCI discovery path, and the x86_64 QEMU exit test uses its debug-exit device. [ACPI system description tables](https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html) · [UEFI loaded image](https://uefi.org/specs/UEFI/2.9_A/09_Protocols_EFI_Loaded_Image.html) · [UEFI boot services](https://uefi.org/specs/UEFI/2.9_A/07_Services_Boot_Services.html)

## 318 · Physical x86_64 UEFI PC

Select a development PC with a working firmware console and a wired COM1 capture path. Use the PC's approved policy for loading development EFI applications. A FAT32 removable volume containing `EFI/BOOT/BOOTX64.EFI` can be used to capture the early loader and kernel diagnostics. Record whether firmware starts the EFI application, whether the UART shows `UEFI_HANDOFF_V1` and `ACPI_PC_V1`, and the first failure or unsupported device. Capture the PCI IDs for the actual boot storage and input controllers.

Full acceptance requires a supported root disk on the physical PC, an EL0 shell, timer and secondary CPU results, input, and confirmed physical power-off. The x86_64 kernel supports legacy VirtIO PCI and can select a native AHCI or NVMe boot disk from the UEFI device path. Both native paths pass write, flush and cold-reopen tests in QEMU. Native USB boot storage and physical PC acceptance remain pending. See [storage portability](storage-portability.md) for the supported device and partition layouts.

## 319 · Pine64 ROCKPro64 candidate

Use the ROCKPro64 RK3399 as the first non-Pi AArch64 candidate. Collect the U-Boot version, exact board revision, firmware-provided DTB, serial configuration and removable-media controller IDs. In an existing U-Boot session, `version` and `bdinfo` provide initial inventory. Preserve the board's normal boot firmware while collecting data. [U-Boot ROCKPro64 and RK3399 documentation](https://docs.u-boot.org/en/stable/board/rockchip/rockchip.html)

The QEMU AArch64 EFI loader currently accepts the QEMU GICv2/PL011 layout. A ROCKPro64 port needs its own early console and platform layout, firmware DT discovery, and a supported block or network driver. Its acceptance capture must show the board DT, a working timer, a mounted root, and execution of a known EL0 app from the shell.

## 320 · StarFive VisionFive 2 candidate

For VisionFive 2, capture the installed OpenSBI and U-Boot banners, PCB revision, firmware DTB and removable-media identity. In the boot logs, record the boot hart, available harts, SBI implementation and configured console. Collect this from the installed firmware while keeping the current boot medium available for recovery. [U-Boot VisionFive 2 documentation](https://docs.u-boot.org/en/stable/board/starfive/visionfive2.html)

The RV64 QEMU test covers an SBI/FDT entry, multicore and single-hart execution, a VirtIO root, EL0, and persistence on reopening the disk. A physical VisionFive 2 port needs the JH7110 console and interrupt-controller bindings, board memory layout, and a native boot-medium driver. Its acceptance capture must show the selected media, online harts, execution of a known user program, and a clean boot of the same medium after an SBI system reset.
