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

The AArch64 VFS mounts a validated v7 partition at `/data` for reads. A
pending committed journal requires a writable transport with durable flush.
The monitor's `datacheck` runs the metadata validator against the mount.

`scripts/fsck-v7.ps1` checks a regular image using the supplied journal and
home-range geometry. Supply `-VolumeLba` to check inode and allocation
metadata, and `-Replay` to apply the committed transaction before validation.
Host tests interrupt commit and replay at LBAs above 4 GiB and verify whole
old or new contents. A QEMU fixture exercises the mount and recovery path.

Live v7 mutation, an inode allocator, indexed extent trees, and reflinks
remain open.
