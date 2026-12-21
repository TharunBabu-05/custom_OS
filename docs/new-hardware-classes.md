# Hardware class qualification (361–365)

## Embedded and Zero 2 W

Build the existing BCM283x kernel and verified SD image. The SD fixture uses the
firmware revision pinned by `image-zero2w.py`. The Pi 3 emulator runs the Zero
2 W kernel with its fallback 448 MiB RAM map. The test measures allocated
managed pages at the monitor and after an EL0 shell and checks the card hash
after use.

```powershell
& scripts/build.ps1 -Target rpi_zero2w -KeepBuildFiles
python scripts/test-portability-profiles.py zero --output build/zero-qualification
```

The headless VirtIO reference below runs at 128 MiB and measures memory during
the network service. The Zero 2 W native wireless and physical power checks
are pending. When the board is available, follow the
[Zero 2 W physical procedure](p2-platform-acceptance.md#pi-zero-2-w), record
board and firmware revision, run `meminfo`, `bootstats`, `platformcheck`,
and verify native SD, application launch, timer delivery and actual power-off.
Record measured watts with the meter and supply identified.

## Headless server

The explicit `ouros.startup=server` kernel argument selects a serial-only QEMU
fixture on primary IPv4 10.0.2.15/24. It starts one bounded TCP echo service at
port 7018 with network permission only. It reads the executable from the boot
volume and leaves data writes disabled. The serial monitor remains available
after startup or failure. In an isolated QEMU network run:

```powershell
python scripts/test-portability-profiles.py server --image build/ci-fixture/work.img --output build/server-qualification
```

The test verifies actual bytes, service restart, link teardown and serial
recovery. The virtual address is a fixture convention. Physical server
provisioning requires a supported NIC, board profile and matching boot policy.

## Laptop class

The x86_64 UEFI handoff exposes validated FADT fixed-event metadata. The
serial console enables the supported I/O-port fixed power-button event, polls
and acknowledges its status, and restores the previous enable word on shutdown.
QEMU tests inject a power-button request and require its observation, then
verify PS/2 keyboard input and continued serial operation. Battery, AC adapter and lid require ACPI
namespace/AML and embedded-controller support. S3 suspend requires a platform
wake and device restoration path. These capabilities need implementation and
physical qualification before claiming laptop support.

On the eventual selected laptop, record manufacturer, model, firmware version
and device IDs. Capture AC and battery observations before and after
disconnecting AC, lid and button events, built-in keyboard and touchpad,
clean reboot, and a measured suspend/resume cycle. The current reference
profile is `laptop-uefi` in [workload profiles](../boards/workload-profiles.json).

## RV32 bring-up

```powershell
python scripts/test-riscv32-bringup.py --output build/rv32-bringup
```

The Clang/LLD RV32 gate builds a supervisor ELF and independent userspace
ELF. OpenSBI starts the supervisor at 0x80200000. It establishes Sv32
translations, handles an illegal instruction and supervisor timer, and enters
the preloaded user ELF at 0x80400000. The user ecall returns to supervisor
mode and the emulator exits. This gate is an architecture bring-up milestone;
full OurOS syscall and driver parity are future work.

## Network boot

```powershell
python scripts/test-portability-profiles.py network --image build/x86_64-virt/OurOS-QEMU-x86_64-root.img --output build/pxe-qualification
```

The fixture stages only the hash-matching EFI executable in QEMU's private
TFTP directory and checks the UEFI device path. A modified candidate is
rejected before serving. A missing network payload and rejected candidate
exercise local read-only boot. The test reports pending if the firmware
chooses the local device on the valid network case. The current firmware
has selected local boot; successful PXE, actual network timeout handling,
and firmware-enforced payload authentication remain pending.
