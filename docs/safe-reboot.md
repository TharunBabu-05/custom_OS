# Phase 3 safe reboot

Run `reboot` at the kernel monitor prompt `>`. From the EL0 shell, type
`exit` first. A reboot discards RAMFS and session state. Files committed to
`/data` are available after the next mount.

The command validates the reset mechanism against the live device tree
before touching storage. It flushes a mounted `/data` using the existing
synchronous cache flush. A failed flush leaves the monitor running and
prevents the reset. Once the foreground I/O has finished, the command
stops the owned xHCI controller and waits for the halted status. QEMU's
read-only virtio backend instead waits for a device reset. The Pi SD
handoff uses synchronous read-only PIO. A storage stop failure also
prevents reset. The UART has time to transmit the final line before reset.
If a PSCI request returns, the monitor reports that storage is quiesced.

The Pi 5 uses the BCM2712 power-management watchdog and the default
firmware boot partition. QEMU `virt` uses PSCI `SYSTEM_RESET` through the
device-tree `hvc` or `smc` method. [Pi watchdog driver](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/drivers/watchdog/bcm2835_wdt.c) · [Pi 5 device tree](https://raw.githubusercontent.com/raspberrypi/linux/rpi-6.12.y/arch/arm64/boot/dts/broadcom/bcm2712-ds.dtsi) · [QEMU virtual board](https://raw.githubusercontent.com/qemu/qemu/v9.2.0/hw/arm/virt.c)

## Power off with an RTC wake alarm

`poweroff wake <SECONDS>` on the Pi 5 stops the network worker, flushes
`/data`, and stops secondary CPUs before it calculates the relative wake
time. It verifies the alarm before halting the storage controller. It
preserves a previously enabled alarm and refuses the shutdown in that
case. If storage quiesce fails after arming, it attempts to cancel the
new alarm and reports the cancellation result. Allow at least ten seconds
for the remaining shutdown and firmware handoff.

For the physical test, use EEPROM settings `POWER_OFF_ON_HALT=1` and
`WAKE_ON_GPIO=0`. Keep the power supply connected. With no other RTC alarm
armed, run the following at the Pi monitor.
[Raspberry Pi RTC documentation](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#real-time-clock-rtc)

```text
datacheck
rtcalarm
poweroff wake 120
```

Capture the verified wake timestamp and standby transition, then wait for a
fresh boot banner without touching power or the power button. After boot,
exit the shell and run `rtcinfo`, `rtcalarm`, and `datacheck`. Compare the
mounted generation and bank validity with the pre-shutdown report. The
bootloader version can affect whether the pending flag survives startup.
[EEPROM release notes](https://github.com/raspberrypi/rpi-eeprom/blob/master/firmware-2712/release-notes.md)

## Verify on the Raspberry Pi 5

Apply the boot update to the existing header-UART installation. With the
automatic shell open, hash the fixture already saved during Phase 0, then
exit to the monitor, check both banks, and reboot.
[Windows update and rollback](boot-updates-tharun_verified.md)

```text
sha256 /data/phase0/large.bin
exit
datacheck
reboot
```

The monitor should print `Reboot: storage synchronized and idle. Reset via
BCM2712 watchdog.` Wait for the fresh kernel banner and automatic shell.
Then hash the file again and check the mounted generation.

```text
sha256 /data/phase0/large.bin
exit
datacheck
timertest
```

The hashes should be identical, and `datacheck` should still match the
mounted generation from before the reset. If using a clean `/data`, first
copy `/boot/LARGE.BIN` to `/data/phase0/large.bin` after creating `/data/phase0`.
The fixture SHA-256 is
`a8c7ef11b44f99d24ca05a81a5cee1be9ed05f4ea2f12df3b83bc2b90e851aa3`.

The first Pi run reached a fresh kernel banner after the watchdog reset.
Warm boot left the SD host looking ready, so storage tried SD and timed out.
The follow-up uses `/chosen/bootloader/boot-mode` to select USB mass storage
when firmware booted the kernel that way. On the corrected build the Pi
returned to the automatic shell, mounted generation 14 with both banks
valid, and reported the same fixture SHA-256. The periodic timer test
passed after reset.
[First capture](../proofs/pi5-shell-workflows-2026-11-22.txt) · [Passing capture](../proofs/pi5-safe-reboot-2026-11-22.txt) · [Firmware properties](https://www.raspberrypi.com/documentation/computers/configuration.html#common-bootloader-properties-chosenbootloader)

## Host verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-reboot.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test -KeepBuildFiles
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -Reboot
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-shell-qemu.ps1 -PeripheralIrq
```

The native test checks the pinned Pi device tree, both generated QEMU device
trees, and the command sequence. It checks refusal on a busy or failed flush,
a storage halt timeout, and an unsupported target, and verifies that an
unmounted `/data` needs no flush.

Both QEMU profiles produced a fresh boot banner with and without mounted
USB storage. The data test wrote a 16 KiB fixture, observed the same
SHA-256 and snapshot generation after reboot, and verified that the boot
region stayed byte-for-byte identical. The RAMFS marker disappeared after
reset and the periodic timer passed again. Both profiles also remounted
read-only virtio storage after reboot with the disk hash unchanged.

## Boot update

The initial boot-update ZIP was built from `a2358ac` plus the preceding working-tree
phases and Phase 3. The updater passed its preview, installation and rollback
checks. Preview against the verified Phase 2 payload selected `OUROS.IMG`
only. The corrected build used for the successful Pi run is in the Phase 4
boot update. [Current boot update](shell-workflows.md#build-and-verify)

| File | SHA-256 |
| --- | --- |
| `OurOS-Pi5-header-boot-update.zip` | `25113927a30cccaa0884761e3c1e83f50b0eec858e19a24fface4fa715e6653b` |
| `OUROS.IMG` | `d60ec052f83150fe3345942113b90b4c9e6ca4dbf7963d1c1174bbaf295cdfc9` |
