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

Use `datascrub` to verify the next eight scrub steps on a checked volume.
Each step scans an inode or verifies one logical file block through the
normal checked extent reader. Repeat the command to resume and use
`datascrub reset` to start over. On error the monitor prints the inode, its
name, the logical block, and the extent root. The scrub reads published
inodes while the system remains usable between slices. `datacheck` still
provides the whole-volume reachability and bitmap check.

Use `scripts/backup-v7.py backup` and `restore` with a regular offline disk
image and `--host-compiler`. The ZIP records the complete disk hash and
size. Restore verifies payload and destination hashes, runs offline v7
validation, and skips zero spans on sparse-capable storage. Whole-image
preservation keeps on-disk ownership, modes, and sparse allocations.

The feature matrix tests legacy feature 0 as read-only and features 7 and
15 as writable under AArch64, RV64, and x86_64 QEMU. It checks data across
architecture handoffs and compares the complete data partition bytes after
attempted writes to an image with an unsupported feature bit. It also
checks that wide-file volumes remain writable on AArch64 and are refused
without writes on RV64 and x86-64.
[Compatibility gate](../scripts/test-v7-scale.py)

In the checked layout, the 64-bit feature field at superblock offset 64 uses
bit 0 for checksums, bit 1 for ownership, and bit 2 for shared extent paths.
The journal reserves at least 21 sectors. Zero selects the legacy read-only
layout. Each checked extent leaf contains up to eight 56-byte rows
with a logical block, a physical block, a run length of one, and a SHA-256
digest of the full 4 KiB data block. Reads verify that digest even when the
request covers only part of a block.

Feature bit 1 enables persistent Unix ownership and mode bits. Inodes
store the mode and its presence bit at byte 96, UID at 104, and GID at 112,
each in a 64-bit little-endian field. UID and GID values are limited to 32 bits.
New entries inherit the caller's UID and GID and apply the caller's umask.
Directory search and parent permissions govern path traversal and mutation.
Rename and snapshots preserve inode credentials. Use `scripts/mkfs-v7.py`
to create a new image with an empty ownership-enabled `/data` from an
existing disk image. The source image is opened read-only.
Use `--path-cow` for a new volume that supports shared extent paths, and
`--data-mib` to size the final partition for larger files and snapshots.
All systems mounting a volume formatted with `--path-cow` need a reader
that supports feature bit 2.

Use `--wide-files` to create a new v7 volume for AArch64 with shared extent
paths and sparse files up to 8 GiB. The option sets superblock feature bit 5
and enables up to six radix index levels. The byte limit describes logical
size. Actual data and index blocks consume space from the partition: a
dense file needs about 14% more for its extent tree, so `--data-mib`
accepts up to 16384 MiB with `--wide-files` and 1024 MiB without. The
current RV64 and x86-64 runtimes reject this volume before journal replay.
Memory mapping still has a 32-bit file size limit.

To upgrade a checked v7 volume from a shut-down guest or device, run
`python scripts/recover-pi5.py upgrade-wide-files source.img wide.img --host-compiler PATH`.
This checks the copied image with its original features, enables shared
extent paths and wide files, then checks it again before publishing it.
Keep the source image for rollback. An upgrade requires an empty journal
and a new destination path.

On a wide-file volume, a write that fills a fresh eight-block extent leaf
with nonzero data reserves the leaf's data blocks as one contiguous run,
so one-block holes left by deleted files do not scatter a large file. An
append starts its search after the file's previous root, which is written
after its data. When no free run is long enough, the write falls back to
single blocks. On a fragmented test volume, 512 KiB written in one call or
in 64 KiB appends takes 16 runs (one per leaf) instead of 26 and 22.
Volumes without the wide-file bit allocate as before.

## Large indexed volumes

On the writable AArch64 v7 mount, `dataquota /data/DIR INODES BLOCKS`
sets limits for a subtree. Zero disables a limit. `dataquota /data/DIR`
reports limits and current usage. Every reachable descendant name consumes
one inode. Regular files consume one logical block per 4 KiB rounded up,
including sparse holes and reflinks. The subtree root itself consumes no
quota. A move charges the destination subtree, and the journal commits the
operation only if every affected quota fits. Physical space is tracked
independently. Use quota-aware kernels for all writes to a quota-enabled
volume. Older kernels can read the volume and can write without enforcing
these limits. File-level recovery exports do not preserve quotas.

`snapshotinfo` lists snapshot roots, pending reclamation and free space.
`snapshotinfo /data/SNAPSHOT` counts physically shared and exclusive blocks
for that snapshot, including extent metadata. `snapshotdetach` removes a
snapshot from the visible namespace. Each `snapshotreclaim` invocation
then commits up to four deletion transactions, allowing foreground writes
between invocations. The deletion cursor persists across power loss. The
next writable mount resumes it. `unsnapshot` retains synchronous cleanup.

Use `fsck-v7 --inode ID`, `--block N` or `--quota /DIR` for read-only
inspection. The inspector verifies metadata and data checksums before
reporting owners, parent inode and basename, extent sharing, and reserved
regions. Inspection cannot be combined with replay or repair.

`mkfs-v7.py --large-index --path-cow --data-mib 192` creates a volume with
feature bit 3 set. Older readers reject that feature. Existing v7 volumes keep
their original inode layout and 16 MiB write limit. The Pi acceptance image
and AArch64 QEMU image for this batch enable the larger format.

The root inode retains 42 direct inode-block references. Four dynamically
allocated indirect groups support up to 16,752 inode IDs on a volume with
32 base inodes. The fourth group uses the previously reserved root field at
offset 80. Readers limited to three groups reject volumes that grow into the
fourth group. Trailing empty inode blocks and their unused indirect groups are reclaimed transactionally.
A persisted allocation cursor avoids scanning occupied records from the start
on each create. The name index uses a 4 KiB table of 2,048 buckets. A bucket
selects a chain of inode IDs by parent ID and name. Lookup compares names in
the inode records, and fsck verifies bucket membership, directory reachability,
and allocation ownership. Create, unlink, and rename update the index and
inode records in the same redo transaction.

Large file copies write an unnamed inode in bounded journal transactions and
verify each chunk before publishing the destination name. Mount recovery reaps
an interrupted copy. Guest backup restore on v7 builds a sibling staging
directory and publishes the complete tree with one directory rename. A power
cut before publication may leave a `.restore-*` staging directory for inspection
and cleanup. An existing destination stays intact.

Indexed volumes support files up to 128 MiB. AArch64 file descriptors accept
up to 64 KiB per write to v7. Each successful write commits independently.
After an interruption, replay preserves completed writes and restores either
the prior or committed state of the interrupted operation. The host scale
test uses a dense 128 MiB file. The guest test writes 2 MiB in bounded chunks,
extends a sparse tail to 128 MiB, and checks the recovered image with an
independent SHA-256 implementation.

`unsnapshot /data/checkpoint` detaches a snapshot created on the indexed
format. The detach and durable deletion marker commit together. Later
transactions reclaim descendants and keep extents referenced by surviving
files. A writable mount or `fsck-v7 --replay` resumes pending reclamation.
Offline checks reject inconsistent indexes and bitmaps on indexed volumes.
The existing reconstruction repair flow remains available for older layouts.

`python scripts/fsck-exchange.py IMAGE` opens a regular image read-only and
checks the third MBR slot for the `/exchange` FAT32 volume. It validates both
FAT copies, cluster ownership, directory records, and file-length agreement.
[Host scale and interruption tests](../tests/ourfs_v7_scale_host.c) ·
[QEMU capacity test](../scripts/test-v7-capacity.py) ·
[Exchange consistency checker](../scripts/fsck-exchange.py)

`exchange on` checks ownership, chains and both FAT mirrors before enabling
writes. `exchange check` reports allocation consistency. On a read-only
exchange mount, `exchange repair` reconciles a torn mirror when the live
mapping is unambiguous, frees orphaned chains and corrects valid FSInfo
records. It preserves bad-cluster markers and refuses cross-linked trees.
For an unmounted host image, use `python scripts/fsck-exchange.py IMAGE --repair`.

`maint scrub INTERVAL BUDGET` checks published data from the backing device in
small steps. `maint status` reports the last failing inode and block. Use
`maint trim INTERVAL` to scan free blocks periodically on a writable v7 volume.
Trim checks the journal before each batch. It needs a transport that
advertises discard, such as a compatible NVMe or VirtIO block device.

Boot with `ouros.root=data-overlay` to use `/data/root` as the persistent layer
for ordinary root paths including `/etc` and `/home`. The initial mount seeds
hostname and board data from RAMFS. System mount points, `/tmp`, `/var` and the
built-in README continue to use their existing backends. An invalid or
incomplete root marker leaves RAMFS active and the persistent tree accessible
through a successful `/data` mount. Rescue startup uses RAMFS.

Boot with `ouros.root=v7` to mount the checked, ownership-enabled OurFS v7
root tree directly at `/`. `/etc`, `/home`, `/sys` and `/var` live on disk.
The namespace grafts `/boot`, `/data`, `/dev`, `/proc`, `/tmp` and `/mnt`
onto that root. `/tmp` uses volatile RAMFS storage with page-backed buffers
for files up to 1 MiB. `/data/root` exposes the same persistent root tree
for maintenance. A failed volume or root check selects the RAM root and
prints the reason on the serial console. With `ouros.startup=init`, the
boot-selected `INIT.ELF` runs as PID 1. It adopts and reaps orphaned
processes from its PID namespace and returns control to the monitor at
shutdown.

`/proc/storage` reports I/O sectors, syncs, boot-average rates and the
device write-cache depth for each storage mount. It also reports the
deferred-file queue on `/data` and shared cache and discard counters.


Create, replace, truncate, unlink and rename publish inode and allocation
changes through the redo journal. A reflink publishes a second inode pointing
to the same immutable extent tree or leaf chain. Updating either file allocates
fresh blocks before committing the replacement. Writes on the original
layout support files up to 16 MiB, subject to free space and journal capacity for bitmap changes. The
writer keeps blocks referenced by the committed inode and bitmap intact
until publication. Unlink and truncation reclaim unreferenced blocks.
Checked files up to eight blocks (32 KiB) write a single extent leaf, while
larger files write a multi-level indexed extent tree (`OURIDX7\x80`, up to
`OURFS_V7_TREE_MAX_LEVEL = 4`, with nine 48-byte child entries per index node
carrying child sector SHA-256 digests). Readers skip non-overlapping subtrees
during indexed lookups, and the validator, reader, releaser, and repair engine
support sparse multi-level trees up to level 4. Inode allocation reuses free
entries first and expands dynamically by allocating 4 KiB blocks of eight
512-byte inodes (`ROOT_EXT_COUNT`, 42 direct slots plus one 4 KiB indirect
table block in root inode 1, up to `OURFS_V7_INODES = 4096`), reclaiming empty
trailing extension blocks on unlink, rename replacement, aborted staging, and
repair.

New trees group logical blocks into fixed ranges so a positioned write
replaces only the affected data blocks and their extent paths. Feature bit 2
allows reflinked files to keep sharing untouched paths after an edit. On
older checked volumes the writer uses the same positioned path for
exclusive trees and can rebuild an older tree or detach a shared root on
the first edit. `datainfo` and `fsck-v7` report reserved, allocated and free
4 KiB blocks. Failed allocations return `ENOSPC`. Reflinks and snapshots
count shared blocks once.

On AArch64, buffered descriptors and `MAP_SHARED` aliases of the same v7
file see a common resident page. Open descriptions keep their inode after
rename, pathname replacement or unlink. Unlink and replacement remove the
name transactionally. A detached regular inode retains its extents until
the last descriptor or mapping closes. A writable AArch64 mount or
`fsck-v7 --replay` validates and reclaims detached inodes after a restart.
Other readers require support for detached inodes to open a volume that
still contains one.

Multiple writers can open an inode. The existing boot-CPU filesystem broker
serializes mutations. Each append takes the current inode length and publishes
one write before the next mutation. Explicitly positioned writes use their
supplied offsets and overlapping writes follow broker completion order.

Truncate invalidates resident file pages wholly beyond EOF. Access to such
a page faults until the file grows to cover it again. The unused tail of the
last page is cleared on shrink. A successful `fsync` writes back dirty resident pages for the
inode, including pages dirtied through another descriptor. `msync` writes
back the requested writable mapped range. Both calls return writeback
errors to EL0. AArch64 permits 32 dirty shared file pages at once. At
the limit, a write fault tries to flush the faulting file. If that cannot
free a dirty slot, the fault is denied. A successful flush write-protects
the resident aliases and invalidates their translations so the next store
registers the page as dirty again.

The monitor command `snapshot /data/source /data/checkpoint` copies a
directory tree with no data-block copies. Trees up to 20 entries that fit
in existing free inode slots commit in a single atomic transaction. Larger
subtrees or snapshots requiring inode table expansion stage a detached
`V7_STAGED_DIRECTORY` root (tracked in root inode 1) and clone descendants
incrementally across bounded WAL batches using per-directory resume cursors,
rolling back cleanly on `FS_NO_NODES` or `FS_NO_SPACE`, promoting descendants,
and attaching the snapshot root atomically in the final two-sector commit. A
snapshot of `/data` itself requires that the volume contain no reserved
credential, audit, or package paths.

`scripts/fsck-v7.ps1` checks a regular image using the supplied journal and
home-range geometry. Supply `-VolumeLba` to check inode and allocation
metadata, `-Replay` to apply the committed transaction before validation, and
`-Repair` (`fsck-v7 --repair`) to run `ourfs_v7_repair`: replay or clear a
corrupt journal, reclaim interrupted snapshot staging subtrees, clear cyclic,
orphan, duplicate, or cross-linked/corrupt inodes, reclaim trailing empty
inode extension blocks, and reconstruct the allocation bitmap. In the OurOS
monitor, `datarepair` runs the same repair path on a mounted or unmounted v7
`/data` partition so an interrupted staging snapshot can be recovered and
mounted with `datainit`. Host tests interrupt commit and replay at LBAs above
4 GiB, test L1/L2/L4 sparse trees, direct/indirect inode expansion and
reclamation, 224 multi-transaction snapshot cut points, and full volume repair.
QEMU exercises live VFS mutations, inode expansion, multi-transaction snapshots,
`fsck-v7 --repair`, `datarepair`, and retention across reboot.

`scripts/test-v7-workload.py` starts two EL0 processes on a checked scratch
volume. Each writes a staged file, patches its second page through a shared
mapping, flushes it, and publishes it with rename. The host stops QEMU at
selected publication and durability markers. After each restart it verifies
both files against independently generated hashes, checks that acknowledged
generations survived, and runs the offline v7 validator.

`scripts/test-v7-scale.py` checks a 16 MiB sparse file across reboot,
compares mounted space totals with fsck, and stops QEMU after mapped
writeback acknowledgments. Its interchange mode swaps the architecture's
boot partition while preserving the same checked v7 partition. It checks
the file bytes, ownership and mode offline after each guest writes.

## Page cache

The kernel keeps clean pages of v7 regular files in a page cache
(`filesystem/page_cache.c`, task 533). Pages are keyed by inode and page
index and stamped with the volume revision; every v7 mutation advances
the revision, so a cached page is never served after any change. A miss
reads the missing run of up to 16 pages (64 KiB) with one v7 read. The
cache grows while the general zone's free pages stay above the high
reclaim watermark (to at most three quarters of RAM, 256 MiB), then reuses
its own pages in clock order, and the PMM's reclaim takes pages back from
it under pressure (see [reclaim](core-vm-smp.md#memory-reclaim)). Its
entries and hash table live in whole PMM pages, not the kernel heap.
`fileinfo` reports cache occupancy, activity and the cumulative `mapped`
count. When a regular v7 file mapping faults, the VM can take ownership of
the clean cache page with its tail zeroed at EOF. Shared and private aliases
start from that same frame. Private writes copy the frame, while shared
writes are visible to buffered reads and use the existing v7 writeback path.
`pageaudit` counts transferred frames as user pages. Direct I/O uses the
positioned-read path, and file faults still respect the PMM user reserve.
`scripts/test-page-cache-qemu.py` builds a 96 MiB large-index volume with
a 64 MiB file and reads it twice from QEMU. `scripts/test-v7-workload.py`
checks frame transfer, shared writeback across a restart and journal replay
after abrupt stops.

## Snapshot capacity, discard and compression

Multi-transaction snapshots check free inode slots, inode-table growth and
directory-index capacity before writing staged state. Persistent mutations run
serially on the boot CPU. Journal replay and snapshot recovery reclaim
abandoned staging after an interruption.

On a writable v7 volume, run `datatrim` from the monitor. The command checks
the filesystem and discards committed free blocks on a transport that advertises
discard, currently VirtIO block. It scans at most 4096 blocks per invocation.
Use the reported continuation block as `datatrim <block>` to continue until the
cursor reaches the volume size.

Use `python scripts/mkfs-v7.py SOURCE.img DEST.img --compressed` to create a
fresh compressed v7 data partition. The incompatible feature bit requires a
compression-aware reader. Use a logical backup and restore to migrate files
between formats. LZ4 reduces the number of sectors written for compressible
data. Each logical block still reserves one 4 KiB allocation unit and retains
the checksum of its decoded bytes. Existing release images use the standard
uncompressed format. On a compressed volume, `datacompress /data/PATH`
shows the policy. Use `datacompress /data/PATH on` or `off` to control
compression of newly written blocks. New files and directories inherit
their parent's policy. Existing allocated blocks retain their encoding
until changed. The root directory uses the volume default. Older readers
that support the compressed format can still read and validate the data,
although older writers do not apply the per-inode policy.
