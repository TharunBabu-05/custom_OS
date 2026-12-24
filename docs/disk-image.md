# Experimental Pi 5 disk image

New images default to snapshot v4 with sixteen file/directory nodes,
16384 bytes per file and a 1 MiB data partition. `V4CHK` passes on Pi.
Both QEMU profiles pass larger installed programs and binary file cold-boot
checks. Use the Windows updater for routine kernel and app changes on the
supported header boot volume. A full image replaces `/data`; export and
explicitly convert first if needed. See [boot-file updates](boot-updates.md)
and [v4 storage](data-v4.md).

The Pi verifies the preceding profile example:
save and automatic new-shell loading on the same boot, with expansion.
The Pi now verifies setenv/getenv and a value retained across exec. New profiles
save data-only settings to /data/session.env and load at shell startup;
bounded variable/status expansion is also available. New acceptance is pending.
New variables inherit privately across spawn/pipelines and survive exec;
PATH controls shell lookup and HOME supplies cd without a path. The Pi now
verifies the preceding bare HELLO lookup and shell exec to ECHO with cleanup.
MVCHK and DIRCHK now pass on Pi. Old v1/v2/v3 volumes remain
supported without conversion. Back up and explicitly migrate files before a
full-image upgrade. New `replace`, EL0 `PUBLISH` and validated `appupdate` keep
these formats unchanged; their physical acceptance is pending.
Pi now verifies DEMO.BAK restore, file sizes and text readback, plus MVCHK
rename/leases and DIRCHK nested paths. Disk formats remain backward compatible.
The latest Pi capture passes v2 capacity and USB recovery; installed-shell and
power-cycle checks remain pending. The [USB reliability fix](usb-storage-reliability.md)
resolved the earlier write failure for that test. New images add serial data
export and validated restore into an empty volume; physical backup/restore
acceptance is pending.
The latest Pi capture verifies ELF processes, protection, preemption and local
installation, user tools/sleep, interactive shell, copy/hash/sync and child
spawn/wait/timeout/early terminal handoff, IOCHK and file output/copy cleanup.
Pipe self-tests and shell pipelines now also pass on Pi, as does v2 capacity.
Installed-shell persistence and backup/restore need a fresh Pi run. Storage remains
opt-in with `storageinit`, `datainit`, then `write`/`cat` or file handles under
`/data`. BOT endpoint recovery and the WCE=0 cache check now pass on the Pi.
Earlier Pi runs also verify cooperative contexts/stacks/sleep/exit, exception
return, GICv2/timer IRQs, MMU protection, USB/FAT reads and DNS/Internet ping.
EL0 application/protection/preemption tests now pass on Pi. Physical power-cycle
persistence and the new backup/restore tests remain.
The full [OS/driver checklist](os-status.md) records what is still missing.

Builds now preserve previous and newly generated images in the local
[`image_files` folder](image-archive.md), then clean known stale build outputs.
The newest complete header disk image is
`image_files/OurOS-Pi5-header-experimental-sd.img`; older versions have readable
phase or date/time filenames directly in that same folder.
Each completed build also generates `OurOS-Pi5-header-experimental-sd.zip`
(or the debug-console equivalent) in `image_files`, checks its decompressed
SHA256 against the entire disk, and preserves the previous ZIP under a dated
name. Both `.img` and new `.zip` files remain ignored by Git (existing Git
history is preserved), and new release packages are distributed via GitHub Releases
using `scripts/publish-release.py`. Extract the
image before flashing. This ZIP contains the whole disk, whereas the existing
`ouros-rpi5-boot-files.zip` contains only individual boot files.

The user has successfully booted the header-console image from a **32 GB USB
pendrive**, without a microSD card. The retained `-sd.img` filename does not
restrict the disk image to SD media. Firmware can load it from USB; kernel
USB disk access is a separate feature. On the header build `storageinit` now
uses experimental USB2 BOT when SD is absent/unclocked, then attempts FAT32
at `/boot`. The full read path passes QEMU tests and now has Pi sector/file-read
evidence. See [pendrive test instructions](usb.md). Run `storageinit` before
`usbtest`/`usbenum` on a fresh boot.

For a CP2102 connected with ordinary jumper wires to the **40-pin header**,
use the separate [header-console image and wiring guide](rpi5-header-uart.md):
`build/rpi5-header/OurOS-Pi5-header-experimental-sd.img`.
Build it with `scripts/image-rpi5.ps1 -Console header`. The default image
described below continues to use the small 3-pin connector.
The header-console kernel has now booted on the user's real Pi 5 with working
commands and advancing uptime; see [hardware evidence](pi5-hardware-verification.md).
That observation applies to the tested header variant, not the default UART10 image.

The deliverable is `build/rpi5/OurOS-Pi5-experimental-sd.img`, a 128 MiB
partitioned disk image for Raspberry Pi 5 Model B. This is a real disk-image
file, unlike `ouros-rpi5.img`, which contains only the kernel.

This remains an experimental kernel, not a completed operating system.
The header variant has physical Pi evidence for memory, RAMFS, USB/FAT,
foreground WPA3/DHCP/DNS/Internet ping, MMU protection and timer interrupts.
Data mount/write/read/sync, task I/O and EL0 execution now have Pi evidence.
Data persistence across power-cycle needs its own physical test. The default
UART10 variant's hardware boot and the limited SD-handoff driver remain
unverified. See the [feature/driver checklist](os-status.md) for exact scope.
RAMFS remains the volatile root; `storageinit` attempts a separate read-only
mount of supported SD or USB boot FAT32 at `/boot`. The current image adds
EL0 applications, timer preemption, quoted arguments, private cwd, user utilities,
sleep/wake and local ELF installation.
General raw writes, HDMI/GUI, USB keyboard and a package manager remain absent.
Only the new preformatted `/data` partition accepts writes; boot FAT metadata
and files remain read-only.
Use the serial connector selected by the image's console profile.

## Rebuild

From the repository in **Windows PowerShell**:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1
```

This rebuilds the Pi kernel and boot package, constructs the disk image, verifies
it, then promotes the verified file to the delivery path. It writes only normal
files under `.dist/` and `build/`, never a physical disk. Existing image output is
replaced only after the new candidate passes validation.

Adjacent files:

- `OurOS-Pi5-experimental-sd.img.sha256`: image checksum.
- `OurOS-Pi5-experimental-sd.img.json`: layout and per-file hashes.

To recheck it without rebuilding:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/verify-rpi5-image.ps1 -Image build/rpi5/OurOS-Pi5-experimental-sd.img -Manifest build/rpi5/OurOS-Pi5-experimental-sd.img.json
Get-FileHash build/rpi5/OurOS-Pi5-experimental-sd.img -Algorithm SHA256
```

## Layout

| Item | Value |
| --- | --- |
| Disk length | 134,217,728 bytes (128 MiB) |
| Sector size | 512 bytes |
| Partition table | MBR, FAT32 type `0x0c` and OurOS data type `0xda` |
| Partition start | LBA 2048 (1 MiB alignment) |
| FAT partition length | 258,048 sectors (126 MiB) |
| Data partition | LBA 260096, 2048 sectors (1 MiB); snapshot v4 by default |
| FAT reserved sectors | 32 |
| FAT copies | Two, 2048 sectors each |
| Cluster size/count | 512 bytes / 253,920 clusters (FAT32 by cluster count) |
| Backup boot sector / FSInfo | Partition-relative sectors 6 / 7 |
| Volume label | `OUROSBOOT` |

`scripts/image-rpi5.ps1` is a deliberately narrow host-side FAT32 image writer,
not a target filesystem driver. It supports up to eight root directory clusters, no
subdirectories, and only nonempty 8.3 filenames for this fixed payload. It rejects
unsupported input. The filesystem fields follow Microsoft's FAT specification;
the image is also read independently rather than trusting the writer alone.

Boot filenames are explicitly shortened, with matching `CONFIG.TXT` settings:

| Disk filename | Source |
| --- | --- |
| `OUROS.IMG` | Unchanged `ouros-rpi5.img` kernel bytes |
| `PI5.DTB` | Unchanged, pinned `bcm2712-rpi-5-b.dtb` bytes |
| `CONFIG.TXT` | Reviewed Pi config with only the two filenames replaced |
| `COPYING.TXT`, `LICENSE.TXT` | Unchanged upstream notices |
| `README.TXT`, `SOURCE.TXT` | Limitations and asset provenance |
| `FW43455.BIN`, `WIFINV.TXT`, `WIFICLM.BIN` | Pinned radio firmware, board NVRAM and CLM inputs |
| `WIFILIC.TXT` | Unchanged upstream vendor copyright/license notices |

No custom armstub, Linux kernel, EEPROM update or recovery binary is included.
The existing Pi EEPROM firmware must support the selected boot path. The exact
EEPROM version on the user's board has not been recorded.

The complete disk image includes the four radio assets; the separate
boot-files-only ZIP does not. `wififiles` verifies the three input hashes.
`wifiload` keeps the Wi-Fi CPU halted and uploads/reads back firmware
and packed board settings. Later startup, FullMAC and foreground WPA3/IP now
have Pi evidence; use the current [network guide](wifi-dns.md) for the full
sequence. Long-lived renewal/rekey/background networking remain unfinished.
The image verifier checks
the radio revision, exact file lengths and SHA256 pins, including the notices.

## Verification and limits

The verifier checks the MBR and partition extent, FAT32 BPB and cluster count,
boot/FSInfo backups, FAT mirrors, reserved entries and free-space count. It then
uses the separately supplied 7-Zip reader to decode the partition table, test
the FAT filesystem, extract the file chains, and compare every file's length and
SHA256. It also checks the pinned DTB, expected config and AArch64 kernel header.
`scripts/test-rpi5-image.ps1` also passed rejection tests for a corrupt MBR,
a damaged FAT mirror, and altered kernel bytes. It mutates a test copy only.
These checks validate this fixed image format, not arbitrary FAT
volumes or all SD firmware behavior.

Existing kernel evidence covers A53/A76 QEMU monitor execution, EL1/EL2 firmware
handoff, deliberate exceptions and GDB startup checks. No QEMU Pi 5 model or
physical board test of the default UART10 image is claimed. The separate header
variant has the observed hardware results linked above. See [Pi 5 boot guide](rpi5-boot.md) for the register/firmware references,
wiring, expected output and remaining entry-state assumptions.

## Physical use

Unlike the raw kernel, this whole-disk `.img` has the layout expected by an image
writer. Writing it to a microSD card replaces its partition table and filesystem
contents and can destroy existing data. The build tools never write physical
storage; the user has separately deployed the header image for its boot test.
Identify the exact card, back up its contents and explicitly confirm the write
before proceeding. Do not select a disk based only on its advertised capacity.
The unused capacity on a larger card is not automatically partitioned or expanded.

Verify a new artifact on a Pi 5 using the captured UART banner and working
`info`, `cpuinfo`, `uptime` and `echo` commands. The image manifest records
the profile's previous boot evidence separately from verification of the
current build. The header UART profile has physical boot evidence, and the
dedicated UART10 profile awaits its first recorded boot. An HDMI monitor is
optional for this UART check. [Pi hardware results](../proofs/README.md)

## Factory A/B acceptance validation

Building with `image-rpi5-ab.py --acceptance` validates the image before publication.
Run the same read-only check on an extracted factory image with
`python scripts/image-rpi5-ab.py verify <image.img>`.
It checks the partition layout, both boot kernels and configs, the boot selector,
`SLOTSTAT.BIN` and its two mirrors, the v7 header and sentinel, and both signed
release fixtures against the image's disposable test fingerprint. Existing
A/B installations with boot history use the live release acceptance checks.

## Signed slot B staging

The host script `image-rpi5-ab.py stage` builds a separate disk image
from a standard OurOS A/B image and a release candidate. It verifies a
detached signature using the specified release public key, checks the
candidate SHA-256, and byte-compares slot B after staging. It also checks
that bytes outside B match the input. The A/B selector keeps A as the
default. The transport accepts local files or a direct HTTPS image URL
with sibling `.json` and `.sig` files. The JSON fields are `format`
(`ouros-pi5-stage-b`), `bytes` (134217728), and `sha256` (lowercase hex).
Sign the exact JSON bytes with `openssl dgst -sha256 -sign`.

The Pi monitor's `bootslot` displays the firmware partition and tryboot
state when the firmware supplies them. `test-pi5-hil.ps1 -ExpectedSlot A`
and `-ExpectedSlot B` check the reported partition in the UART capture.
See the [Pi 5 release acceptance](rpi5-release-acceptance.md) for physical
trial boot and watchdog fallback results.

## Published Pi 5 images

The README links the current network-recovery image. These archives in
`image_files/` are earlier or more specialised builds.

- The [experimental A/B image](../image_files/OurOS-Pi5-header-AB.zip) adds
  `OUROSA` for the normal boot, `OUROSB` for the firmware trial boot and
  recovery monitor, and a separate FAT32 `/exchange` partition. Both boot
  slots use the same `/data` partition. This archive has host verification.
- The [release acceptance ZIP](../image_files/OurOS-Pi5-header-release-acceptance.zip)
  contains the A/B kernel in both slots, initialized installer state, a
  checked v7 volume and signed test bundles. Its signed commit and fallback
  passed QEMU. [Acceptance procedure and SHA-256 hashes](rpi5-release-acceptance.md)
- The [full-distribution acceptance ZIP](../image_files/OurOS-Pi5-header-distribution-health.zip)
  includes application and kernel debug symbols, checked v7 storage and the
  opt-in signed trial health check. A physical Pi 5 passed its A/B trial,
  watchdog rollback and trial health checks on December 12, 2026.
  [Hardware sessions](feature-status.md#raspberry-pi-5-hardware-sessions)

To build the header-console image locally:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header -DataVersion 5 -CrashSymbols -CompressBootAssets -KeepBuildFiles
```

The raw image is `build/rpi5-header/OurOS-Pi5-header-experimental-sd-extents-v5.img`.
The builder also writes and verifies local ZIPs in `image_files/`. Git ignores
new `.zip` and `.img` files, so releases go out through GitHub Releases with
`scripts/publish-release.py`. To build an image that runs only signed
programs, see [signed execution](integrity.md).
