# Owned file handles and cooperative task I/O

The [latest Pi excerpt](../proofs/pi5-file-task-io-verified-2026-11-13.txt)
now verifies filetest, taskiotest before/after USB attachment, automatic close,
zero remaining handles and heap/page restoration with MMU/timer enabled.
The next milestone is [EL0 applications](user-applications.md).

This phase gives kernel applications an open/read/write/seek/close interface
over the existing RAM root, read-only `/boot`, and persistent `/data` routes.
Each open handle has its own offset, access mode and owner. This is the next
application foundation after cooperative task contexts and storage writes.
It does not introduce loaded programs, EL0 processes, system calls or preemption.

The [Pi write/sync capture](../proofs/pi5-usb-data-write-sync-2026-11-13.txt)
confirms that the previous USB fix now mounts `/data`, writes and reads
`hello-after-reboot`, and completes `sync`. The drive reports WCE=0; one BOT
stall was recovered, and the data snapshot advances from generation 1 to 2.
There is no second boot banner in that capture. A repeated `storageinit` or
`datainit` in the same session does not prove persistence across a power cycle.

## Interface and ownership

There are 16 handle slots. Successful opens return opaque tokens containing a
generation, so closing a file and reusing its table slot does not make an old
token valid again. A nonzero owner identifies the monitor or a cooperative
task. Another owner cannot use or close that owner's handle. Task identities
must remain distinct when a scheduler slot is reused.

Multiple read handles may share one file, each with an independent offset.
A write handle holds an exclusive lease: it cannot coexist with another
reader or writer for that file. External writes, touches and renames respect
the lease. A read-only RAMFS handle pins the inode, so unlink can remove the
name while the reader continues to see the original bytes. Open writers,
mapped files, and files with active advisory locks retain their unlink
protection. Closing the final reader reclaims an unlinked inode. Aliases are
resolved before lease checks, and comparisons respect path components.

These checks are ownership rules inside a trusted, single-core kernel. They
are not yet a user/process security boundary. Raw filesystem backends remain
kernel internals. All handle operations complete in foreground context without
yielding. Timer IRQ handlers neither access files nor modify the handle table.
Static scratch storage keeps whole-file updates off the guarded task stacks.

The monitor modes are:

| Mode | Behavior |
| --- | --- |
| `r` | Open an existing file for reading |
| `rw` | Open an existing file for reading and writing |
| `w` | Open for writing with create/truncate behavior |

The core exposes explicit READ/WRITE and CREATE/TRUNCATE flags. Directories
cannot be opened as files. `/boot` remains read-only, including attempts to
create or truncate a file. An unavailable `/data` mount remains unavailable.
The handle layer does not format or mount a disk automatically.

Read access on v6 extents supports the 32-bit descriptor size range.
Other mounts retain the 64 KiB read limit. Writable files follow
their mount's size limit, including 4 KiB on RAMFS and 32 KiB on extents v5.
On v5, positioned writes, appends and truncation assemble the replacement
file sector by sector in a fresh extent. The kernel flushes the payload and
verifies its digest and zero padding from the device before publishing a new
bank. Older snapshot formats use the whole-file path.
An ordinary write starts at the current offset and preserves bytes after the
replaced range. It advances the offset by the number of bytes written.
Seek accepts a signed offset relative to `set`, `cur`, or `end` and permits
positions from zero through the file's current end. Zero-length operations
leave the file length and offset intact.

Argument, ownership, bounds, lease and backend failures leave the handle's
offset unchanged. A failed persistent commit retains the data filesystem's
existing failure policy: further writes require a reboot. Successful `/data`
updates already commit synchronously; closing a handle is not a substitute
for the volume's durability checks. Owner cleanup releases remaining handles
on explicit exit, implicit return and scheduler cancellation.

## Phase 27 EL0 file handles

The original open, read, write, seek, and close calls keep their argument
layouts and return conventions. The extended operations share the same
handle table, owner checks, and canonical path leases.

| Feature | EL0 interface and behavior |
| --- | --- |
| Exclusive creation | Pass `UOS_WRITE`, `UOS_CREATE`, and `UOS_EXCL` to `uos_open`. An existing path returns `UOS_EEXIST`, including when reached through an alias. |
| Append mode | Pass `UOS_APPEND` with write access. Each ordinary write starts at the current EOF and advances the cursor past the new bytes. An explicit seek still controls subsequent reads. |
| Handle metadata | Syscall 58, `uos_fstat`, returns byte length, cursor, and read/write/append flags in `struct uos_file_info`. The reserved field is zero. |
| Positioned read | Syscall 59, `uos_pread`, reads from an explicit byte offset and preserves the cursor. At or beyond EOF it returns zero bytes. |
| Positioned write | Syscall 60, `uos_pwrite`, writes at an explicit offset, including on append handles, and preserves the cursor. The offset may reach EOF, and a write there extends the file. |
| Resize | Syscall 61, `uos_ftruncate`, shrinks or zero-extends a writable file within its mount limit. Shrinking clamps a cursor beyond the new end. |
| Shell append | `PROGRAM >> PATH` creates or appends to a file. `LEFT \| RIGHT >> PATH` applies the same mode to the last stage. Syscalls 62 and 63 use the existing stdio argument layouts and require an output path. |

Positioned transfers accept up to 512 bytes per call. New handle calls
report stale or foreign handles as `UOS_EBADF`. Output pointers are checked
before use. The kernel updates cached length and offset after a successful
backend commit. Each shell output write is a separate commit, so a child
that exits after writing can leave the bytes it already appended.

From the EL0 shell, run `source -e /boot/FDCHK.OSH` to exercise all seven
features in temporary files.

## Phase 28 Descriptor lifecycle

| Feature | EL0 interface |
| --- | --- |
| Duplicate a handle | Syscall 64, `uos_fd_dup(handle, 0, 0)`, creates a token owned by the caller. Both tokens share a file length, cursor, append mode, and path lease. |
| Reduce access | Pass `UOS_READ` or `UOS_WRITE` as the second argument to duplicate with that access. The new access must be a subset of the source token's rights. |
| Control append mode | Syscall 65, `uos_fd_set(handle, UOS_APPEND, enabled)`, changes the shared append mode through a writable handle. |
| Close on exec | Set `UOS_CLOEXEC` in `uos_open`, use it as the third argument to `uos_fd_dup`, or set or clear it using syscall 65. The flag applies to one token. A successful `exec` closes marked handles. A failed `exec` preserves them. |
| Inspect active tokens | Syscall 66, `uos_fd_list`, returns the caller's explicit handles in a fixed 392-byte table with shared offsets and per-token access and flags. Unused entries are zeroed. |

Each duplicate uses one of the 16 handle slots. Closing a token releases its
slot immediately. The underlying file's original read or write lease lasts
until the last reference closes, including when only a reduced-access
duplicate remains. Separate calls to `uos_open` still have independent
cursors. The inventory excludes kernel-managed stdin and stdout handles.
Those streams retain the existing lifetime across `exec`.

## Monitor commands

| Command | Purpose |
| --- | --- |
| `fopen <path> r\|rw\|w` | Open a file and print its handle token |
| `fread <handle> <count>` | Read 1–512 bytes and advance that handle's offset |
| `fwrite <handle> <text>` | Write text at the current offset |
| `fseek <handle> <signed-offset> set\|cur\|end` | Move the current offset within the file |
| `fclose <handle>` | Release the handle and its path lease |
| `fileinfo` | Inspect handle usage and limits |
| `filetest` | Exercise the handle interface using volatile RAM files |
| `taskiotest` | Exercise file ownership and automatic cleanup in cooperative tasks |

Handle values are generated at runtime. Substitute the token returned by
`fopen` wherever `<handle>` appears below; do not type the angle brackets.

First test a volatile file:

```text
fopen /tmp/fd-demo.txt w
fwrite <handle> hello-file-handles
fclose <handle>
fopen /tmp/fd-demo.txt r
fread <handle> 5
fseek <handle> 0 set
fread <handle> 32
fclose <handle>
cat /tmp/fd-demo.txt
rm /tmp/fd-demo.txt
fileinfo
```

The first read should return `hello`; seeking back to zero permits reading
the complete text. Close the write handle before opening a reader. Attempting
`write` or `rm` on the same file while a handle pins it should report that it
is busy. A closed token should be rejected if used again.

## Pi acceptance run

After flashing the new full image and cold-booting, run these commands one at
a time, waiting for each prompt:

```text
mmuinit
irqinit
timerstart
filetest
taskiotest
fileinfo
storageinit
datainit
datainfo
cat /boot/CONFIG.TXT
storagetest
filetest
taskiotest
fileinfo
heaptest
pagetest
timerinfo
timerstop
```

`filetest` uses RAM files; it does not write `/data`. `taskiotest` requires the
MMU and running timer IRQs, just as the existing cooperative task tests do.
Check that the tests report PASS, the monitor returns, and handles belonging
to exited tasks have been released. Do not start the optional USB enumeration
tests before `storageinit`, because those tests consume controller state.

Test the actual persistent handle route separately:

```text
fopen /data/fd-demo.txt w
fwrite <handle> saved-by-file-handle
fclose <handle>
fopen /data/fd-demo.txt r
fread <handle> 64
fclose <handle>
sync
datainfo
fileinfo
```

Then power-cycle without reflashing. Capture the new boot banner and run:

```text
storageinit
datainit
datainfo
cat /data/fd-demo.txt
fileinfo
```

Expect `saved-by-file-handle`. A reboot creates a fresh handle table, so old
handle tokens are not retained; the saved file contents are what this check
must establish. Reflashing the full image replaces `/data`, so it cannot serve
as this persistence check. If mounting or an update fails, preserve `datainfo`
and `storageinfo` output and stop further data writes in that session.

## Validation status and remaining application work

Native handle tests pass for independent offsets, owner/stale tokens, leases,
table exhaustion before mutation, bounds, readonly boot access, memory and
backend failures, persistent writes/remount and cleanup. The source image
remains unchanged; only an in-memory test disk is written. Existing storage
and snapshot-failure regression tests also pass. New Pi acceptance remains
pending; the earlier hardware capture establishes the underlying mount/write/
sync behavior described above.

QEMU A53/EL1 and A76/EL2 checks pass across two cold boots per profile:
handle writes/seek preserve the expected committed file, monitor handle 48
survives repeated task-I/O tests, six handles auto-close per run, stale and
readonly access fail, and heap/pages restore. Independent host decoding verifies
both snapshot headers and payload hashes, generation 4 and exact contents.
Boot files, MBR, data superblock and unused sectors remain unchanged. Existing
scheduler/refusal/register/IRQ/fatal-fault tests also pass through EL1/EL2 entry.

Reproduce with `scripts/test-files.ps1`, `tests/manual/test-files-qemu.ps1` and
`scripts/test-tasks-qemu.ps1 -Handoff` after building the handoff-test kernel.
Logs: `build/phase-files-final-native.log`, `phase-files-qemu.log`,
`phase-files-task-regression.log`, `phase-files-storage-native.log`,
`phase-files-image.log` and `phase-files-image-negative.log`.

The full image is 134217728 bytes (128 MiB), ZIP 826133 bytes, and Pi kernel
397028 bytes. Kernel/BSS/stack reservation ends at `0x161000`, below the DTB
at `0x200000`. Full disk SHA256:

```text
927d8b20ebb42e3f74ede5a9687b76c12ac21f638e25997f255caa81cc9e1e5b
```

Both partitions, FAT/files, kernel header and decompressed ZIP hash verify.
Corrupt MBR/FAT/kernel/data extent/data payload and wrong-console images are
rejected. Prior full IMG/ZIP are preserved flat in `image_files`, including
`OurOS-Pi5-header-experimental-sd-20261113-012649-655.img` and
`OurOS-Pi5-header-experimental-sd-20261113-012653-423.zip`.

The next application steps are executable loading, a user address space,
EL0 entry and a syscall interface, followed by broader task creation,
blocking I/O and preemptive scheduling. File handles prepare a stable API for
that work; built-in monitor commands and cooperative test workers remain
kernel code. The full subsystem list is in [os-status.md](os-status.md).

## Numbered descriptors

New programs can use `uos_nfd_open`, `uos_nfd_read`, `uos_nfd_write`,
`uos_nfd_seek`, `uos_nfd_close` and `uos_nfd_dup2` from `user.h`.
Each process gets 16 slots and starts with stdin, stdout and stderr at
0, 1 and 2. Spawn and pipeline redirection supplies the initial streams.
An open returns the lowest free slot. Closing a slot releases its
underlying object when the last alias closes.
The kernel dispatches reads, writes, readiness checks and final closes
through a descriptor operations table.

`dup2` replaces the destination slot and preserves shared file offsets.
An optional `UOS_CLOEXEC` applies to that destination slot. Successful
exec closes marked slots and all socket, timer and channel slots, following the
existing process lifetime rule for those objects. Legacy `uos_write`
and `uos_stdin` follow slots 1 and 0, so they also honor `dup2`.

Wait on numbered descriptors by passing `UOS_EVENT_FD` to
`uos_event_wait` with the descriptor number as the object. Regular files
are readable even at EOF. Pipeline endpoints can report read readiness,
write readiness or hangup. Terminal input returns `UOS_EAGAIN` when no
byte is queued for the caller. An invalid or closed slot reports
`UOS_EVENT_ERROR`. Explicit pipe I/O uses the existing blocking scheduler
path. Numbered I/O transfers at most 512 bytes per call.

Use `uos_nfd_udp_open` for a connected datagram socket, or
`uos_nfd_tcp_open` for a TCP client. `uos_nfd_tcp_listen` and
`uos_nfd_tcp_accept` return descriptors. Poll a listener for read readiness
before accepting. TCP write half-close uses `uos_nfd_tcp_shutdown_write`,
and its acknowledgement can be watched through `UOS_EVENT_FIN_ACK`.
Socket reads and writes can return `UOS_EAGAIN` while awaiting progress.
UDP retains its 256-byte datagram limit and TCP its 512-byte transfer limit.
Aliases share the socket, and dropping network permission closes its slots.

`uos_nfd_timer_open`, `uos_nfd_timer_arm_us`, and
`uos_nfd_timer_disarm` control a timer. Read readiness indicates pending
expirations. A read of at least eight bytes returns one `uint64_t`
expiration count and consumes that count across all aliases. A read
with no pending expiration returns `UOS_EAGAIN`.

Use `uos_nfd_port_listen`, `uos_nfd_port_connect` and
`uos_nfd_port_accept` to get descriptors for named IPC. Wait for read
readiness to accept a pending connection. An accepted channel uses
`uos_nfd_read` and `uos_nfd_write` for one message per call, up to
96 bytes. Empty queues and full peer queues report `UOS_EAGAIN`.
A short buffer, a zero-length message or a file attachment makes a
nonzero byte read return `UOS_EMSGSIZE` and leaves the message queued.
Use `uos_nfd_channel_send` and `uos_nfd_channel_recv` for full message
records, file-handle passing and optional timeouts. File attachments
retain the existing file-handle ABI and rights checks. Closing the last
listener alias closes its channels, following the named-port lifetime rule.

The legacy file, socket, timer and IPC calls retain their ABI. A numbered
channel can communicate with a peer that opened its endpoint through
the legacy token API. Numbered pipe endpoints come from the shell or
process pipeline API.

In the EL0 shell, `run /boot/FDNUM.ELF` tests file and exec semantics.
The numbered-descriptor QEMU suite also covers policy checks, a binary
pipeline, terminal readiness, mixed socket/timer waits, TCP client and
server I/O, numbered IPC (`run /boot/CHANCHK.ELF num`) and compatibility
with the legacy ABI.

## Immutable boot file cache

On AArch64, ELF loading and mapped-file faults read immutable FAT32 boot files
through the same bounded cache of 16 file pages. `fileinfo` reports cache hits
and fills. Matching immutable VM image and mapped-file pages share physical
backing. Private writes still use copy-on-write. An explicit block-cache reset
invalidates the file-page cache. Live mutable mappings share by pinned inode
identity.
Writable files bypass the boot cache and use the filesystem's existing
identity and coherency rules. On OurFS v7, reopening a replaced path selects
the new inode while a pinned old mapping keeps its original inode. RAMFS
refuses removal while a mapping pins the file.
