# OurOS compatibility catalog

Generated from the platform profiles. Firmware entries name supported handoff interfaces. Reference run artifacts record the QEMU executable version. The listed memory floors are profile requirements.

| Profile | CPU architecture | Machine / board revision | Firmware | Coverage |
| --- | --- | --- | --- | --- |
| [aarch64-qemu-virt](../boards/profiles/aarch64-qemu-virt.json) | aarch64 | virt-9_2 | firmware-fdt | QEMU reference (firmware-fdt) |
| [rpi5-header](../boards/profiles/rpi5-header.json) | aarch64 | bcm2712 / d04171 | firmware-fdt (EEPROM revision unrecorded) | Historical physical UART on f385bb78c4a8 |
| [rpi_zero2w](../boards/profiles/rpi_zero2w.json) | aarch64 | bcm2837 | firmware-fdt, board-default | Pending qualification |
| [rv64-qemu-virt](../boards/profiles/rv64-qemu-virt.json) | riscv64 | virt | sbi | QEMU reference (sbi) |
| [x86-64-qemu-pc](../boards/profiles/x86-64-qemu-pc.json) | x86_64 | pc | multiboot1, multiboot2, uefi | QEMU reference (multiboot1) |

## aarch64-qemu-virt

- Profile devices: `mmio 0041:0011 pl011`, `virtio-mmio 554d4551:0002 virtio-blk`.
- Media: qemu-virtio-blk. Minimum RAM: 256 MiB.
- Required checks: console, allocator, monotonic, timer-irq, page-permissions, ipi, shutdown.
- Physical reference board qualification is separate.
- Evidence: [architecture.md](../docs/architecture.md), [test-platform-foundations.py](../scripts/test-platform-foundations.py).

## rpi5-header

- Profile devices: `mmio 0041:0011 pl011`.
- Media: usb-bot. Minimum RAM: 1024 MiB.
- Required checks: console, allocator, monotonic, timer-irq, page-permissions, ipi, shutdown.
- Memory floor is a profile requirement and has not been tested at that exact size.
- Exact-revision platform conformance, HDMI and broader storage qualification are pending.
- Evidence: [pi5-preview-uart-2026-12-19.txt](../proofs/pi5-preview-uart-2026-12-19.txt), [pi5-installation-and-acceptance.md](../docs/pi5-installation-and-acceptance.md), [pi5-cold-wifi-and-dma-preflight-2026-11-09.txt](../proofs/pi5-cold-wifi-and-dma-preflight-2026-11-09.txt).

## rpi_zero2w

- Profile devices: `mmio 0041:0011 pl011`.
- Media: sdhci. Minimum RAM: 448 MiB.
- Required checks: console, allocator, monotonic, timer-irq, page-permissions, shutdown.
- The RAM floor is the fallback board map; native SD and serial have only emulator coverage.
- Physical firmware boot, Wi-Fi, power and shutdown qualification remain pending.
- Evidence: [test-portability-profiles.py](../scripts/test-portability-profiles.py), [new-hardware-classes.md](../docs/new-hardware-classes.md).

## rv64-qemu-virt

- Profile devices: `mmio 0000:16550 ns16550`, `virtio-mmio 554d4551:0002 virtio-blk`.
- Media: virtio-mmio. Minimum RAM: 128 MiB.
- Required checks: console, allocator, monotonic, timer-irq, page-permissions, ipi, shutdown.
- Physical RV64 reference board remains to be qualified.
- Evidence: [riscv64.md](../docs/riscv64.md), [test-platform-foundations.py](../scripts/test-platform-foundations.py).

## x86-64-qemu-pc

- Profile devices: `ioport 0000:16550 ns16550`, `pci 1af4:1001 virtio-blk`.
- Media: virtio-pci. Minimum RAM: 128 MiB.
- Required checks: console, allocator, monotonic, timer-irq, page-permissions, ipi, shutdown.
- Physical PC and native storage controllers require separate qualification.
- Evidence: [x86_64.md](../docs/x86_64.md), [test-platform-foundations.py](../scripts/test-platform-foundations.py).

## Hardware onboarding

Record a board revision, firmware revision, UART settings, and enumerated device IDs. Validate the profile with the platform profile tool and register the individual serial endpoint. Run the candidate against the profile and attach the typed result and a filtered support bundle to the compatibility issue. Update the catalog only once its evidence covers the claimed configuration. [Hardware runner guide](platform-operations.md) · [Open a compatibility issue](https://github.com/TharunBabu-05/custom_OS/issues/new)

## Workload and architecture bring-up profiles

See [workload profiles](../boards/workload-profiles.json) for the headless and laptop classes. The [new hardware class guide](new-hardware-classes.md) records the narrower RV32 emulator bring-up, Zero 2 W SD and UEFI network-boot qualification scope.
