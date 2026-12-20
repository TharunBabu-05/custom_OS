# Native storage and portable volume access

## UEFI PC boot

The x86_64 EFI path reads the PCI function and SATA port or NVMe namespace from the firmware device path. The kernel refuses to try another disk when that native device is unavailable. The AHCI adapter accepts a directly connected SATA disk with 48-bit LBA and 512-byte logical sectors. It uses one polled command slot and reserved DMA memory. It bounds command completion, stops the port on timeout, and exposes writes only when the disk advertises 48-bit flush support. [AHCI specification](https://www.intel.co.jp/content/www/jp/ja/io/serial-ata/serial-ata-ahci-spec-rev1-3-1.html)

The NVMe core can bind an explicit namespace from the first active-namespace list page. It exposes 512-byte block operations over supported 512-byte through 4 KiB logical formats and preserves neighboring data when updating part of a larger LBA. Queue recovery reopens the same namespace ID and checks the raw controller serial, NGUID, EUI-64, capacity and logical sector size before resuming. The AArch64 QEMU monitor can mount a selected namespace read-only with `removable mount ns ID`.

## Partition selection

The partition reader supports GPT with up to 128 standard-size entries and four primary MBR entries. GPT checks the header and entry-array CRCs, partition bounds, overlaps, and duplicate partition GUIDs. It can recover from the backup table. MBR selection uses the eight-digit disk signature and two-digit partition number, for example `1234abcd-01`. The selector rejects a duplicate identifier across candidate disks. [UEFI GPT disk layout](https://uefi.org/specs/UEFI/2.11/05_GUID_Partition_Table_Format.html)

Use `storageinit PARTUUID` on the AArch64 monitor to select a FAT32 boot volume on the attached disk. The override is refused on managed A/B media. The x86_64 EFI loader passes its boot-device path and the kernel uses the GPT partition GUID from that path when present. Without an explicit ID, a GPT FAT32 mount requires exactly one EFI System Partition. OurFS data discovery and the signed A/B installer continue to use their established MBR layouts.

## Foreign volumes and removable media

- `mediamount PATH` mounts a regular exFAT or ext4 disk image read-only at `/mnt/media`. `mediamount nvme0 [PARTUUID]` mounts a whole NVMe namespace or one selected primary partition on AArch64 QEMU. Use `mediaeject` after closing handles and leaving the mount.
- ext4 accepts clean, 32-bit layouts with extent-based regular files and linear directories. It refuses features requiring journal replay, metadata checksums or indexed directories. exFAT accepts clean 512-byte-sector volumes with one FAT and exposes ASCII names. It checks the main boot checksum and file entry-set checksums. Class-specific fixture tests read exact bytes and verify the source images retain their hashes. [ext4 on-disk layout](https://www.kernel.org/doc/html/latest/filesystems/ext4/super.html) · [Microsoft exFAT specification](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification)
- On AArch64 QEMU, `removable mount` selects NVMe and `removable mount usb` selects secondary USB mass storage. Either can opt into FAT32 writes with `rw`. `removable eject` checks for open handles, flushes a writable volume, and detaches its controller. `removable lost` requires confirmed physical absence at the selected controller or USB root port, then discards pending writes and invalidates the mount once it is idle.

Physical PC verification, recovery on real 4 KiB NVMe media, writable foreign filesystems, SD hot-remount, and USB hub-child storage rebind remain open. The root USB/SD media retains its existing boot-session ownership.

## Verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build-x86_64.ps1
python scripts/test-pc-storage.py
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
python scripts/test-storage-portability.py --host-compiler gcc --qemu --root-image $image
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-watchdog-nvme.ps1
```

Set `$image` to a known AArch64 FAT32 boot fixture. The PC test writes to temporary copies. The AArch64 USB test opens the original boot fixture read-only.
