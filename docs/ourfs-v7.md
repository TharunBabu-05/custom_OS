# OurFS v7 metadata and recovery

The redo journal records up to 56 sector replacements per transaction. The
original nine-sector layout still supports eight replacements. Targets are
64-bit LBAs within the configured home range. The
engine flushes the payload before publishing the commit marker, flushes the
marker before overwriting home sectors, and flushes the home writes before
clearing the marker. A SHA-256 seal covers the destinations and payloads.
Replay verifies the complete transaction before writing any home sector.

The volume uses 4 KiB allocation blocks, an on-disk inode table, a free-space
bitmap, and linked extent leaves. File sizes and logical block numbers are
64-bit. Missing logical ranges read as zeros. The validator checks parent
reachability, directory cycles, duplicate names, cross-linked blocks, and
agreement between referenced blocks and the bitmap.

The AArch64 VFS initially mounts a validated v7 partition at `/data` for reads.
A pending committed journal requires a writable transport with durable flush.
The monitor's `datacheck` checks the mounted volume. `datawrite on` enables
synchronous mutations on checked volumes with a writable transport. These
mutations are root-only on checked volumes created without ownership support.
An I/O or integrity failure during mutation fences the mount until reboot and
journal recovery.

In the checked layout, the 64-bit feature field at superblock offset 64 is
`1` or `3`, and the journal reserves at least 21 sectors. Zero selects the legacy
read-only layout. Each checked extent leaf contains up to eight 56-byte rows
with a logical block, a physical block, a run length of one, and a SHA-256
digest of the full 4 KiB data block. Reads verify that digest even when the
request covers only part of a block.

Feature value `3` enables persistent Unix ownership and mode bits. Inodes
store the mode and its presence bit at byte 96, UID at 104, and GID at 112,
each in a 64-bit little-endian field. UID and GID values are limited to 32 bits.
New entries inherit the caller's UID and GID and apply the caller's umask.
Directory search and parent permissions govern path traversal and mutation.
Rename and snapshots preserve inode credentials. Use `scripts/mkfs-v7.py`
to create a new image with an empty ownership-enabled `/data` from an
existing disk image. The source image is opened read-only.

Create, replace, truncate, unlink and rename publish inode and allocation
changes through the redo journal. A reflink publishes a second inode pointing
to the same immutable extent chain. Updating either file allocates fresh
blocks before committing the replacement. The last inode to release a chain
returns its blocks to the free-space bitmap. Writes support files up to
2 MiB, subject to free space and journal capacity for bitmap changes.
The validator checks every linked leaf and allows sharing at a chain head.
Older checked-v7 readers need the updated validator to mount a volume
containing a multi-leaf checked file. Inode allocation reuses entries in
the formatted inode table.

The monitor command `snapshot /data/source /data/checkpoint` copies a
directory tree in one metadata transaction with no data-block copies. It
publishes up to 20 entries including the new directory, provided that many
free inode slots exist. Snapshot files share immutable leaves and diverge on
write. A snapshot of `/data` itself requires that the volume fit the same
transaction limit and contain no reserved credential, audit, or package paths.

`scripts/fsck-v7.ps1` checks a regular image using the supplied journal and
home-range geometry. Supply `-VolumeLba` to check inode and allocation
metadata, and `-Replay` to apply the committed transaction before validation.
Host tests interrupt commit and replay at LBAs above 4 GiB and verify whole
old or new contents. A checked-volume fixture also interrupts mutation and
then interrupts replay, verifies clone retention, and checks corruption
rejection. QEMU exercises live VFS mutations and retention across reboot.

Indexed multi-level extent trees, dynamic inode table growth, and snapshots
larger than one journal transaction remain open.
