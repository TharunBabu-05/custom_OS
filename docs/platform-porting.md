# OurOS platform profiles and board bring-up

[Board profiles](../boards/profiles) describe the hardware and firmware needed for a supported boot path. The v1 schema requires a profile ID, architecture, machine, firmware list, CPU features, RAM floor, boot media, essential checks, device bindings, known gaps, and repository evidence links. A device identity is a bus, vendor number, device number, and driver. The RAM floor specifies the configuration to qualify.

Use a reference profile to generate a scaffold. The generated firmware JSON holds emulator settings for the initial console and allocator checks. For a new board, implement its startup and linker layout, obtain its hardware description from the firmware or the board's documented source, and adapt the emulator fixture or physical capture procedure. A scaffold is a starting configuration. It still needs its own hardware evidence.

```powershell
python scripts/platform-profile.py validate boards/profiles/aarch64-qemu-virt.json boards/profiles/rv64-qemu-virt.json boards/profiles/x86-64-qemu-pc.json boards/profiles/rpi5-header.json
python scripts/platform-profile.py scaffold boards/profiles/rv64-qemu-virt.json my-board build/my-board
python scripts/test-platform-foundations.py build/reference.img --output build/platform-foundations
```

The QEMU runner uses the three normal kernel builds and copies each disk into scratch space. Its first argument is an AArch64 fixture image used with VirtIO block. The runner generates disposable profiles, boots their firmware settings, and checks the same results on each architecture. Each JSON result records the source revision and input digest, firmware, boot medium, driver bindings, checks, kernel and image hashes, and UART capture hash. It checks the booted revision stamp and requires a clean emulator exit for the shutdown result. For external qualification, provide the expected revision and source input hash from the verified build.

```powershell
python scripts/platform-profile.py evidence $profile $report --revision $revision --inputs-sha256 $sourceInputs
```

## Boot and bring-up contracts

- The shared boot context records accepted RAM and reservation ranges, initial console, boot-medium decision, and firmware table address and length. AArch64 fills it from the FDT and reports the selected storage transport after mounting. RV64 checks its allocator arena against the SBI-provided FDT. x86_64 checks its arena against Multiboot RAM and reservations or the UEFI loader allocation descriptors.
- Overlapping RAM ranges and overflowing address extents are refused. Reserved ranges may overlap because a firmware reservation can cover a smaller kernel reservation. An explicitly selected allocator arena must fit in a RAM bank and avoid reservations or live firmware tables.
- Bring-up checks cover the console, allocation and release of a scratch page, the monotonic clock, timer IRQ delivery, page permissions, and cross-core signaling. AArch64 exercises its permission fault probes. RV64 inspects live supervisor page-table entries and x86_64 inspects isolated user page-table entries. Existing architecture tests also cover user faults. An IPI check can be skipped on a single-core configuration. Profiles that require IPI results cannot qualify with a skip.
- On AArch64, run `mmuinit`, `irqinit`, `timerstart`, `smpstart`, and `smpirq on` before `platformcheck` on a multicore QEMU guest. RV64 and x86_64 run the probe during boot. The normal shutdown paths preserve architecture-specific storage and interrupt cleanup.
- UART records use the `PLATFORM_BOOT_V1`, `PLATFORM_BOOT_MEDIA_V1`, `PLATFORM_DEVICE_V1`, and `PLATFORM_CHECK_V1` prefixes. QEMU AArch64 can refresh VirtIO MMIO results with `platformdevices`. RV64 reports its VirtIO MMIO devices and x86_64 reports PCI bus zero. Pi diagnostics also expose the firmware-described device tree through `devlist` and `devinfo`. An unbound record means there is no active driver in the inventory scope.

The QEMU fixtures cover the selected consoles and buses. Pi 5 evidence in the profile refers to the archived UART session. Exact-revision physical checks remain pending.

See [EFI verification and physical reference ports](firmware-reference-ports.md) for the AArch64 and x86_64 EFI fixtures and the physical evidence requirements.
