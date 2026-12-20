# Pi 5 inventory, backups and recovery

These tools read and write regular disk image files. Work from an offline
copy. Keep the original installation and the archive until the restored
system has booted and its data has been checked.

## Inventory and restore

```powershell
$compiler = '.dist/host-gcc15/mingw64/bin/gcc.exe'
python scripts/recover-pi5.py inventory build/pi5-installed.img
python scripts/recover-pi5.py export build/pi5-installed.img build/pi5-files.zip --host-compiler $compiler
python scripts/recover-pi5.py rebuild build/pi5-files.zip build/pi5-standard.img build/pi5-restored.img --data-mib 32 --host-compiler $compiler
python scripts/recover-pi5.py inventory build/pi5-restored.img
```

Inventory reports the on-disk data format, partition bounds, both boot kernel
hashes, firmware selector and latest valid installer state. During a normal
state publication an older mirror can lag. Invalid copies are reported and
conflicting records at the same generation are rejected.

`rebuild` takes a trusted, standard two-partition Pi boot image and publishes
a new A/B installation at its initial slot and sequence. It restores the
backup into a freshly formatted partition of the requested size. The
`restore` subcommand takes a regular image with the desired layout and
preserves that template's boot partitions and installer state.

The archive hashes the file namespace, UID/GID, supported mode bits, exact
byte lengths, sparse block positions and file content. Restore validates the
archive before applying it, then re-exports the result and compares the digest
before publishing the new file. It supports clean, unencrypted v7 media.
Reflink and snapshot sharing expand into independent files. The current v7
format exposes neither persistent hard-link groups nor symlinks, timestamps,
or extended attributes. The ZIP can contain accounts and private keys.
Keep it protected like the original disk.

## Offline v7 maintenance

```powershell
python scripts/recover-pi5.py grow build/pi5-installed.img build/pi5-grown.img --data-mib 32 --host-compiler $compiler
python scripts/recover-pi5.py restore build/pi5-files.zip build/pi5-grown.img build/pi5-recovered.img --select /example /recovered --host-compiler $compiler
python scripts/scrub-v7.py build/pi5-recovered.img build/v7-scrub.json --budget 512 --host-compiler $compiler
python scripts/list-v7.py build/pi5-recovered.img /recovered --slots 128 --all --host-compiler $compiler
```

Growth requires a clean, unencrypted v7 volume and enough adjacent
unallocated space inside the image file. The requested size is the total
size of /data. The existing allocation bitmap reservation bounds the new
size. Use logical backup and rebuild to cross that limit. The tool checks
the staged image before publishing it to a fresh destination. After an
interrupted operation, rerun against the original image.

Selective restore paths are relative to the v7 volume root. The destination
parent must exist in the template, and the destination path must be free.
The tool hashes the entire logical archive and checks the staged subtree's
bytes, modes and ownership before publishing the output image.

Repeat scrub with the same checkpoint until the last cursor field is `1`.
Exit status `3` reports corruption, with inode and block identifiers when
available. Keep the image offline for the entire scan. Directory listing
returns JSON pages. Omit `--all` for one page and pass its `resume` value
to `--resume` to continue. Edits such as renames invalidate prior cursors
and return status `4` when detected. Each page reports its helper output
size and elapsed time.

The CI durability matrix records QEMU journal cuts before publication,
after publication and during replay on USB, SD and NVMe. The SD path
checks card-ready completion. Physical cache persistence and power-cut
results require evidence from each device.

## Signed configuration migration

The first built-in migration reads a root-owned `/data/app.conf` with mode
`0644` and at most 1 KiB of content. It publishes `/data/app-v2.conf` with
the header `OUROS-CONFIG-2` followed by the legacy bytes. A signed release
can include one nine-byte `MIGRATE.BIN` entry. Use `OUROSMG1A` to publish
the additive sidecar during the observed trial, or `OUROSMG1C` to hold it
until the trial enters commit. The current migrator refuses already-conflicting
files and encrypted data. Install a release with migration support on the
known-good slot before staging a migration bundle.

The installer retains the signed choice in its on-disk state so a committed
trial can resume publication after interruption. It preserves the original
configuration. A failed health check leaves the known-good slot selected.
An additive sidecar may remain after a failed trial and is safe to reuse if
it still exactly matches the original configuration.

## Read-only rescue

Boot with `ouros.startup=rescue` in `CMDLINE.TXT`, or build a separate
header-console rescue image with `scripts/image-rpi5.ps1 -Console header
-DataVersion 5 -Rescue`. Use the existing disk's rescue boot argument when
diagnosing its A/B state. An independent rescue image has its own boot disk.

Run `storageinit` and `osstatus` to inspect the detected installation.
The rescue profile skips automatic shell execution, journal replay that needs
writes, and release reconciliation. `rescue export LBA` prints one raw sector
and SHA-256 for UART capture even when `datainit` cannot mount the data volume.
After making a backup, enter `rescue repair` explicitly to repair an unmounted
data partition. The media stays read-only for later mounts in this session.
Restart in the normal profile for writable service. Preserve the original if
repair refuses the damage.

## QEMU rehearsal

```powershell
python scripts/test-pi5-recovery.py build/pi5-standard.img --host-compiler $compiler --output build/pi5-recovery
```

The test uses newly created scratch images and fixture credentials. It checks
same-generation state conflicts, a failed signed trial, repeated commit
recovery, read-only rescue from damaged media, an explicit journal repair, and
signed application and account recovery after a rebuild into a different
partition size. The report records host rebuild time, total time through guest
verification, verified digests and restoration limits. CI uploads the logs
and report.

The local rehearsal restored a 16 MiB source partition into a 24 MiB target,
including a 128 MiB sparse file. Rebuilding took 8.77 seconds on the local
Windows host and the rebuild through guest verification took 17.19 seconds.
These timings cover scratch images and QEMU. Physical Pi acceptance remains
pending.

## Factory reset

The guided reset procedure is documented in [Pi 5 installation and acceptance](pi5-installation-and-acceptance.md#308--recovery-and-factory-reset). It validates an exact backup round-trip before producing a new factory image from an authenticated release archive. The original offline copy remains available for repair or data recovery.
