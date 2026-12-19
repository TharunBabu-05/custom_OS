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

Flash the [Zero 2 W image](../image_files/OurOS-PiZero2W-uart-acceptance.zip) to
a microSD dedicated to that board. The manifest in the ZIP records the image
and kernel SHA-256 and the pinned firmware revision. The image configures
PL011 on GPIO14 and GPIO15. Connect the 3.3 V UART with shared ground, TX to
RX, RX to TX, and use 115200 baud. [Raspberry Pi UART configuration](https://www.raspberrypi.com/documentation/computers/configuration.html#configuring-uarts)

Capture `zero2w.txt` from power-on and verify the `Board=rpi_zero2w` banner.

```text
meminfo
irqinit
timerstart
timertest
storageinit
appexec /boot/HELLO.ELF
```

```powershell
python scripts/verify-p2-platform.py zero2w build/pi5-p2/zero2w.txt
```

The Zero 2 W package is a boot and UART diagnostic image. It mounts the FAT32
boot partition read-only. Physical boot acceptance is pending.
