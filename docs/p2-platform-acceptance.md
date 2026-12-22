# P2 physical platform acceptance

Use the [Pi 5 P2 acceptance image](../image_files/OurOS-Pi5-header-p2-acceptance.zip)
for the [dual-uplink route test](p2-wired-acceptance.md#route-selection), storage,
and HDMI checks. On the Pi 5 boot into `user:/$`, then enter `exit` to reach
the monitor. Start each capture before powering the board on.

```powershell
Set-Location 'C:\Users\tharu\custom_OS'
New-Item -ItemType Directory -Force build/pi5-p2 | Out-Null
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-console.ps1 -Port COM3 -Log build/pi5-p2/routes.txt
```

## SD and NVMe interrupted-write recovery

Boot the Pi 5 from USB. Prepare a spare SD card or spare NVMe drive with the
[storage cut fixture](../image_files/OurOS-Pi5-p2-storage-cut-fixture.zip).
Flashing this fixture replaces the spare medium's partition table. The Pi
requires the fixture marker and a checked OurFS v7 volume before it writes.
Use an NVMe HAT with firmware enabling the external PCIe controller. Run
`sdinfo` or `pcienvme` to confirm the intended device is present.

On the tasks 266–270 candidate, run `sdprobe`, `sdtest` and `sdwrite` for
the spare microSD. The write test requires the marked fixture, writes a
known pattern in its reserved gap, verifies a flush and readback, then
restores the original bytes. For NVMe run `pcienvme attach`, `pcienvme test`,
`pcienvme recover` and `pcienvme detach`. Recovery rebuilds the queues and
checks namespace identity, serial and capacity before admitting further I/O.
These commands require an unmounted NVMe device. Continue with the cut tests
below on the same marked spare media.

Save the cold-boot capture as `sd-cut.txt` or `nvme-cut.txt`. Start the matching
test and wait for `CUT READY` and the flush confirmation.

```text
sdcut
```

For NVMe use `nvmecut`. Disconnect Pi power at the marker. Leave the same
spare medium inserted, start a new UART capture and power the Pi on. At the
monitor run `sdcut recover` or `nvmecut recover`. The test opens the volume,
replays the committed redo journal, reopens the volume, checks allocation
metadata and compares the recovered SHA-256. A later recovery check also
accepts an already-replayed file and prints `retained`.

```powershell
python scripts/verify-p2-platform.py sd build/pi5-p2/sd-cut.txt build/pi5-p2/sd-reboot.txt
python scripts/verify-p2-platform.py nvme build/pi5-p2/nvme-cut.txt build/pi5-p2/nvme-reboot.txt
```

The QEMU regression runs both transports through sudden emulator termination
at the durable checkpoint and checks replay and a second reboot. Physical
SD and NVMe recovery are pending.

## HDMI desktop at 1920×1080

Connect a 1080p display to HDMI0 before powering the Pi on. Use 1080p as the
display's preferred mode. Capture UART as `hdmi.txt` and collect photos or
video of the four color bars, ANSI colors, scrolled console text and desktop.

```text
fbinfo
hdmimodes
hdmiaudio info
hdmiaudio pcmtest
fbtest
fbon
fbansi
ls /boot
echo HDMI-mirror-ok
desktop on
desktop stats
desktop off
```

Check `1920x1080` in `fbinfo`, watch the directory listing scroll and confirm
that `HDMI-mirror-ok` appears on both the display and in the UART capture.

```powershell
python scripts/verify-p2-platform.py hdmi build/pi5-p2/hdmi.txt
```

Archive the visual evidence alongside the passing transcript. UART reports
the framebuffer mode and draw results. The photos or video establish what
the display actually showed. [Framebuffer commands](hdmi-framebuffer.md)

## Pi Zero 2 W

Build the current Zero 2 W image and flash the generated ZIP's `.img` to
a microSD dedicated to that board. The earlier
[UART acceptance image](../image_files/OurOS-PiZero2W-uart-acceptance.zip)
contains the boot-only profile. The manifest in the new ZIP records the image
and kernel SHA-256, pinned firmware revision and v7 data geometry. The image configures
PL011 on GPIO14 and GPIO15. Connect the 3.3 V UART with shared ground, TX to
RX, RX to TX, and use 115200 baud. [Raspberry Pi UART configuration](https://www.raspberrypi.com/documentation/computers/configuration.html#configuring-uarts)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target rpi_zero2w
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-apps.ps1 -Only shell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-apps.ps1 -Only hello
python scripts/image-zero2w.py build/OurOS-PiZero2W-v7.zip
```

Capture `zero2w.txt` from power-on and verify the `Board=rpi_zero2w` banner.

```text
meminfo
irqinit
timerstart
timertest
storageinit
appexec /boot/HELLO.ELF
datainit
datawrite on
write /data/zero2w.txt zero2w-persistent
cat /data/zero2w.txt
sync
datacheck
```

After successful synchronization, power down and start a separate UART capture
`zero2w-reboot.txt`. Restart the board and run:

```text
irqinit
timerstart
storageinit
datainit
cat /data/zero2w.txt
datacheck
```

Read the card into an image file after the second clean shutdown. Supply that
image for offline fsck and independent sentinel SHA-256 validation.

```powershell
python scripts/verify-p2-platform.py zero2w build/pi5-p2/zero2w.txt build/pi5-p2/zero2w-reboot.txt --disk build/pi5-p2/zero2w-readback.img --host-compiler C:/msys64/mingw64/bin/gcc.exe
```

The current Zero 2 W package includes a 64 MiB FAT32 boot region (including
the MBR gap) and a 64 MiB OurFS v7 data partition. FAT32 `/boot` mounts
read-only and `/data` writes are opt-in. Persistence and independent data
checksums passed the QEMU raspi3b regression. Physical boot, SD readback and
four-core SMP startup are pending.

## Pi 5 Bluetooth and thermal follow-up

With the UART capture running, use `btinfo`, `btprobe`, and `btscan` on the
current Pi 5 build. The scan command attempts HCI Reset, Local Version,
Read BD_ADDR and a three-second passive BLE scan, then disables scanning
and restores UART/GPIO claims. Record the returned address, advertisement
count or the diagnostic phase and status on failure. A nearby advertising
BLE device is needed to establish reception of actual advertising reports.

The historical RTC capture reported an invalid request or response when
querying `rtcalarm`. The current mailbox diagnostic prints the individual
RTC selector, firmware status, tag response and returned value on rejection.
Capture `rtcinfo`, `rtcalarm` and, when no existing alarm is armed, the
`rtcalarm +10`, `rtcalarm wait 20`, `rtcalarm off` sequence. Use the
[platform driver instructions](platform-driver-plan.md) for the cooling fan,
resistor-protected GPIO loopback, RP1 buses and DMA scratch test.
