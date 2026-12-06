# Filesystem namespaces

The FAT32 mount at `/boot` is read-only. A writable transport with flush
support can mount a separate FAT32 volume at `/exchange` using the monitor
command `exchange on`. Prepare the third primary MBR partition as FAT32
(type 0x0b or 0x0c) with two mirrored FATs and a BPB volume label of
`OUROSEXCHNG`. The first primary partition contains `/boot`. The exchange
partition must be disjoint from every other populated primary partition.
The mount enables regular-file creation, positioned writes, truncation, and
unlink for this boot. The driver
writes mirrored FAT entries, short aliases and checksummed VFAT long names.
It stages a new cluster chain before replacing the directory entry and frees
the old chain after publication. FAT32 has no journal. An interrupted
operation can require a FAT checker, particularly if power fails between
mirror writes. The VFS accepts files up to 16 MiB on this mount. Listings use
the short alias when a long name exceeds the directory ABI's 31-byte field.
[Microsoft FAT32 format specification](https://www.cs.fsu.edu/~cop4610t/assignments/project3/spec/fatspec.pdf)

`/proc` generates uptime, memory, CPU, mount, and TCP reports. Every listed
PID has `status` and `maps` entries. Opening a report captures a snapshot so
separate reads on the same handle see consistent bytes. An app can open maps
for itself and its direct children. TCP details require network permission.
`ps`, `df` without arguments, and `netstat -t` read the virtual files.

## Process containers

See [resource groups, syscall filters, and host shares](isolation-runtime.md)
for additional controls and QEMU commands.

`uos_clone_namespace` uses `UOS_SYS_CLONE` with `UOS_CLONE_NEWPID`,
`UOS_CLONE_NEWNS`, or `UOS_CLONE_NEWNET`. It returns zero in the child and
the child's PID in the caller's namespace in the parent. With `NEWPID`, the
child is PID 1 and its descendants get local PIDs. An ancestor can still wait
for or signal its owned child using the PID it received from clone. When PID
1 exits, the kernel stops the remaining members of that PID namespace.

`NEWNS` selects an existing directory as the child's filesystem root. Absolute
paths and absolute symlink targets start at that root. `..` stops at the root,
and `/proc` exposes the process view without global mount or network reports.
The namespace shares the backing filesystem. `uos_pivot_root` narrows an
unshared mount namespace to a subdirectory, resets the working directory, and
closes the old file descriptors. Active shared or file-backed mappings block
the change. The kernel requires filesystem executables and libraries to be
present inside the selected root.

`NEWNET` gives the child private local socket and IPC names with IP networking
disabled. Namespace creation starts with fresh file descriptors and rejects
active shared or file-backed mappings. Ordinary fork, spawn, and exec preserve
the namespace memberships.

Run these commands at the EL0 shell prompt to exercise the launcher and the
isolation checks.

```text
run /boot/CONTAIN.ELF /boot /HELLO.ELF
run /boot/NSCHK.ELF
```

| Device | Operations |
| --- | --- |
| `/dev/null` and `/dev/zero` | EOF and zero-filled reads, respectively. Both discard writes. |
| `/dev/random` | Hardware entropy from RNG200 or Arm RNDR. Availability depends on the platform. |
| `/dev/tty` and `/dev/console` | Foreground terminal input and console output. TTY reads follow terminal ownership and descriptor readiness. Both accept terminal-size queries. |
| `/dev/fb0` | Positioned pixel I/O and a geometry query when firmware supplies a valid framebuffer. |
| `/dev/vda` | Read-only byte I/O on attached virtio-blk and a capacity query. |

RAMFS and v6 support relative and absolute symbolic links with a 32-hop
limit, file hard links, mode bits, per-process umask and creation and
modification times. Opening through a hard link uses the same lease as the
original name. Removing the original name preserves the other links. The
POSIX shim exposes `stat`, `lstat`, `link`, `symlink`, `readlink`,
`unlink`, `chmod`, and `umask`. The single filesystem identity uses
owner permissions, and POSIX `execve` checks the execute bit. UTC supplies
timestamps once set. Earlier time fields can be zero.

The v6 reader accepts both original records and records with inode metadata.
The new records preserve inode numbers, mode and timestamps in the existing
checkpoint transaction. Same-inode records share one extent allocation and
must agree on data and metadata. Use the updated kernel and host inspector
to read checkpoints written by this build. Older v6 readers cannot interpret
the extended records.

In the EL0 shell, substitute your own paths and use a new output file.

```text
tar create-gz /tmp/logs > /tmp/logs.tar.gz
tar verify /tmp/logs.tar.gz
tar extract /tmp/logs.tar.gz boot.log > /tmp/boot.log
/boot/COMPRESS.ELF gzip /tmp/boot.log > /tmp/boot.log.gz
/boot/COMPRESS.ELF lz4 /tmp/boot.log > /tmp/boot.log.lz4
```

The compressor emits standard gzip and raw LZ4 blocks. The gzip decoder
handles stored, fixed and dynamic DEFLATE blocks and verifies every member's
CRC and size. The standalone tool accepts up to 1 MiB of uncompressed
content. Tar retains its 32 KiB uncompressed archive limit. PKGGET checks
the SHA-256 of the downloaded gzip bytes, then validates the ustar archive.
It can save the verified archive or publish an ELF or OPR member whose name
matches the requested destination. The `-CompressBootAssets` image option
stores Wi-Fi firmware as `FW43455.GZ`. The loader verifies the decompressed
image using the existing firmware SHA-256 pin.
[RFC 1951](https://www.rfc-editor.org/rfc/rfc1951.html) · [RFC 1952](https://www.rfc-editor.org/rfc/rfc1952.html) · [LZ4 block format](https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md)
