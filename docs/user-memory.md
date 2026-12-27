# Private dynamic application pages

## Address-based mappings

`uos_mmap` reserves a range in a separate 1 GiB arena per process. Pass
zero to choose a free address or pass a page-aligned address to request
an exact vacant range. Lengths round up to a page. Physical pages and page
tables are allocated on access and charged to the process budget. The
kernel reclaims empty tables as ranges are unmapped. The earlier token
API retains its original layout and quotas for existing applications.
Permission changes and unmaps invalidate translations for the process
before reclaiming its old backing. [Arm translation maintenance](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/LearnTheArchitecture-MemoryManagement-101811_0100_00_en.pdf#page=21)

`uos_mprotect` and `uos_munmap` work on page-aligned subranges with a
contiguous mapping. Protection can be read/write, read-only, or no access.
Mappings are execute-never. A successful unmap releases the address for
reuse. Fork shares writable file pages and applies copy-on-write to
private pages. Exec discards the old address space and exit reclaims it.

Use `UOS_MAP_PRIVATE | UOS_MAP_ANON` for demand-zero memory. File mappings
take a readable file handle and a page-aligned file offset within the
existing file. Use `uos_mmap_fd` for numbered descriptors.
`UOS_MAP_PRIVATE` copies on the first write and never
writes back. `UOS_MAP_SHARED` aliases of the same file
see each other's changes. Writable shared views require a writable handle
and file-write permission. Use `uos_msync` to publish changes to the file.
Unmap also writes changes back and leaves the mapping live if that fails.
The pinned description survives close. Buffered descriptor reads, including
the reads used by sendfile and io_ring, see resident mapped bytes. In-place
buffered writes update those pages after the filesystem accepts the write.
Growth and truncate remain blocked while a mapping pins the file. A shell
process's sync syscall flushes its own writable mappings before flushing the
volume. Writeback preserves the descriptor cursor and ends at the file length.

The QEMU `-GeneralMappings` suite exercises a 64 MiB reservation, 1,280
resident pages, partial protection and unmap, fork, shared and private file
views, and restored PMM, heap and handle counts. `MMAPCHK.ELF` runs from
the EL0 shell.

[Phase 63 demand paging](core-vm-smp.md#demand-zero-pages) adds a separate
private reservation API with deferred backing and resident-page accounting.

[Phase 36 file snapshots and shared views](#phase-36-file-snapshots-and-shared-views)
extends the separate region arena added in Phase 30.

[Demand-paged boot file mappings](#demand-paged-boot-file-mappings) load
read-only FAT32 file windows as they are accessed.

Read the largest available virtual run and failure counters with the
pressure query. [Memory pressure](memory-pressure.md)

The current kernel supports resizing a live page allocation in place. To
test the page syscall and allocator together, run `run /boot/HEAPCHK.ELF resize` in
the serial shell. Expect the PASS message and `child exit=0`. The update
pairs the kernel with the rebuilt allocator applications. The Pi run passed
with child exit 0. [Pi capture](../proofs/pi5-heap-resize-2026-11-21.txt) · [Boot update guide](boot-updates.md)

The Pi's [latest profile capture](../proofs/pi5-session-profile-2026-11-15.txt)
verifies expansion, profile save and automatic loading in a new shell session
on the same boot. A power cycle is not shown. The preceding tests are accepted;
this phase adds private dynamic memory for EL0 applications. The subsequent
[Pi capture](../proofs/pi5-user-memory-2026-11-15.txt) passes the single-process
MEMCHK test and MEMDEMO, with all 20 explicit allocations/frees balanced and
restored resources. Broader lifecycle/concurrent and reboot hardware cases
still need their own evidence.

Applications can now request zeroed memory after loading, use it as normal
read/write storage or a checked syscall buffer, then free it. Each process has
a separate **64 KiB arena: sixteen 4096-byte pages**. Executable pages and the
existing four-page stack are separate and do not consume this quota. Dynamic
pages are readable/writable at EL0, non-executable at EL0/EL1, and unavailable
to other processes. Their virtual addresses may match in different processes;
the backing pages and contents remain private.

This phase is the page-allocation foundation. The subsequent
[byte allocator](user-allocator.md) adds malloc/calloc/realloc/free in user
space without changing these system calls. This page API does not include
shared memory, file mappings, demand paging, swap, copy-on-write or a general
POSIX mmap API. Filesystem and ELF image-size bounds are unchanged.

## Try an application

After the established storage/MMU/timer setup, run at the kernel `>` prompt:

```text
appterm 120 /boot/MEMCHK.ELF
```

Wait for PASS and code 0. The test needs no scratch files and performs no
persistent writes. It checks zeroed allocation/reuse, quota and fragmentation,
invalid frees, cross-page syscall buffers, stale unmapped-buffer rejection,
timer scheduling and resource restoration.

For a small working-buffer example, enter `appshell`, then:

```text
run memdemo
```

Expected output includes:

```text
Application page arena: 64 KiB; live pages=0
Working buffer: 16 KiB; live pages=4; checksum=2088960
Released buffer; live pages=0
```

This allocates four pages, verifies zero contents, fills the whole buffer,
computes a checksum and frees it. It can also be installed on `/data`, used
with `runio`, or connected to another program through the existing pipeline.
When PATH is customized, use `run /boot/MEMDEMO.ELF` explicitly.

These reports describe different owners of memory:

| Interface | Meaning |
| --- | --- |
| Monitor `meminfo` | Physical RAM discovery and kernel page allocator totals |
| Monitor `heapinfo` | EL1 kernel heap objects/pages |
| `uos_memory_info` / MEMDEMO | The calling EL0 process's dynamic page arena |

A 64 KiB application quota does not describe the Pi's total RAM capacity.

## Allocation and ABI

The page-allocation and resize calls use the following ABI.

| Call | Arguments/result |
| --- | --- |
| `ALLOC_PAGES=37` | x0: page count 1..16. Returns a page-aligned positive virtual address, ENOMEM (-13) when no contiguous arena run or backing pages are available, or ERROR for invalid counts/other recoverable mapping errors. |
| `FREE_PAGES=38` | x0: exact base of one live allocation. Frees its entire run. Returns 0 or ERROR; NULL, interior/unaligned addresses, immediate double frees and addresses outside this process's owned allocations are refused. |
| `MEMORY_INFO=39` | x0: writable 48-byte `uos_memory_info`. Returns 0 or EFAULT for invalid output ranges. Fields are page_bytes, limit_pages, live_pages, peak_pages, allocations and free_calls, all uint64_t. |
| `RESIZE_PAGES=44` | x0: exact allocation base. x1: new page count 1..16. Returns 0 on success, including the same size, ENOMEM when an adjacent run or backing pages are unavailable, or ERROR for invalid parameters or a rejected mapping update. |

Runtime wrappers are `uos_alloc_pages`, `uos_free_pages`, `uos_memory_info`
and `uos_resize_pages`.
For example:

```c
int64_t address = uos_alloc_pages(4);
if (address < 0) return 1;
unsigned char *buffer = (void *)(uintptr_t)address;
buffer[0] = 42;
return uos_free_pages(buffer) != 0;
```

Runs are contiguous in virtual address space; physical contiguity is not
promised. Allocation uses free adjacent arena slots. Enough total free pages
can still be fragmented into runs smaller than a request; ENOMEM then leaves
existing data/mappings unchanged. Freed pages become available for reuse.

Resize growth preserves the base address and the existing prefix, and maps
new pages as zeroed RW/NX memory. Shrink unmaps the tail and returns those
pages to the physical allocator. Allocation or table publication failure
preserves the original mappings and contents. `MEMORY_INFO` reports the
new live and peak page counts. The allocation and free counters count their
respective calls, so a resize does not increment either counter.
Memory is zeroed before allocation and wiped before release.

These are ordinary virtual pointers, not generation-tagged handles. Accessing
a freed address faults while it remains unmapped, but a later allocation may
reuse that address. An old pointer with the same numeric value cannot then be
distinguished from the new pointer. Pointer values from another process do
not identify its physical pages; a process can only free its own live run at
that numeric address. These rules differ from the token-based file API.

The current arena layout, relative to `USER_VA_BASE=0x2000000000`, is:

| Offset range | Mapping |
| --- | --- |
| 0x00000..0x0ffff | Up to sixteen static ELF image pages with RX, RO or RW permissions |
| 0x10000..0x1ffff | Unmapped gap below the heap |
| 0x20000..0x2ffff | Sixteen demand-allocated RW/NX arena pages |
| 0x200000..0x27ffff | Shared, private and file-backed VM reservation slots |
| 0x5f0000..0x5fbfff | Up to twelve RW/NX stack pages allocated on demand |
| 0x5fc000..0x5fffff | Four initial RW/NX stack pages |

The gaps around these arenas stay unmapped. The lower stack guard is
the page immediately below offset `0x5f0000`.

The loader accepts ELF files up to 16 MiB. The build gives writable data and
BSS their own RW/NX segment. Small fixed-address images can use the legacy
window above. Larger executables use sparse VM mappings with demand-zero BSS.
`LARGECHK.ELF` exercises over 2 MiB of initialized data, private fork writes,
and cleanup. The shell still fits the older v4 file limit when it has no
writable segments.

PIE executables use separate randomized image, stack and heap addresses on
spawn and exec. The loader uses the platform RNG or the Arm RNDR instruction
and resolves relative relocations before entering EL0. Programs with
`PT_INTERP` use `/boot/LD-OUROS.SO`. Dependency search checks `/boot/lib`
first and the legacy `/boot` location second. Executables loaded from
`/data` can also resolve dependencies in `/data/lib`. The loader validates the
first file it finds under the same signature policy as the executable. It
applies GOT and PLT relocations eagerly and shares byte-identical immutable
segment backing and resident pages across processes. Writable sections and
relocations remain private to each process.

All user pointers, including dynamic buffers crossing page boundaries, still
pass the existing checked user walker. A failed range check happens before
file cursor movement or copying. Executable heap mappings are never offered.

## Lifetime and mapping updates

Spawn starts with an empty private arena; it does not copy the parent's dynamic
pages. Successful exec replaces the image/stack and frees the old arena, while
retaining the existing PID/cwd/environment/handle contract. Failed exec leaves
the old arena and contents intact. Exit, contained faults, timeout, Ctrl+C and
batch teardown reclaim all owned mappings, including allocations the program
did not explicitly free.

Mapping changes run under the canonical kernel root while the user's root is
inactive, with CPU IRQs masked. New backing pages and replacement tables are
prepared before publication. A failed allocation or table publication rolls
back temporary pages without changing the old mappings. Free first publishes
the removal, then wipes/releases the old pages. Mapping changes are brokered
by the boot CPU after worker slices return. A broadcast ASID invalidation
completes before the kernel retires the old table tree.

An internal PMM release failure marks the arena failed, retains unreleased
pages in the owner's cleanup list and contains the process as an internal
fault. Cleanup failure is reported; it is not presented as successful resource
restoration. This is distinct from an ordinary application quota/ENOMEM error.

`appinfo` adds heap_live_pages, heap_peak_pages, heap_allocations and
heap_free_calls. Live pages become zero at teardown. Peak and successful
allocation/free-call counters follow the process across exec; free_calls counts
explicit calls, so automatic teardown can reclaim memory without incrementing
it. Stats of a child that was collected are not a system-wide history.

## Verification

The resize tests inject a failure at each of the five new pages in a
ten-to-fifteen-page growth and check both grow and shrink table publication
failures. The emulator's `HEAPCHK.ELF resize` exercises the new syscall
and the byte allocator through the same user entry point as the Pi. Run it
on both CPU profiles with `scripts/test-shell-qemu.ps1 -UserAllocator`.

`test-user-heap.ps1` runs the actual allocation manager with a PMM model and
real private-table builder. It checks all 136 partial allocation failures,
32 publication failures, release failures, all 12 failure positions when
expanding an existing four-page allocation, zero/reuse, fragmentation,
invalid frees and 3000 operations against independent ownership/occupancy
state. Every live byte and final allocation count is checked. User-MMU tests
also check all dynamic entries, exact permissions, guards and damaged
executable-heap descriptors.

`MEMCHK.ELF` checks actual SVCs and page accesses. Its parent mode repeatedly
starts children that leak pages, exec, fail exec, fault, or time out, then
verifies child results/slot reuse. The emulator also runs all three slots with
PID-specific patterns at identical virtual addresses, tests read-after-free,
NX and both guards as contained faults, and verifies Ctrl+C reclamation.
`MEMDEMO.ELF` covers working buffers, pipes, redirected file output and installed
application execution after a fresh emulator boot.

`test-shell-qemu.ps1 -UserMemory` uses regular scratch disks on A53/EL1 and
A76/EL2. Logs are `build/phase-usermem-*.log`. Source image and boot/unused
sectors must remain unchanged, with owned handles zero and PMM/kernel-heap
counts restored. The supplied single-process Pi MEMCHK/MEMDEMO now pass;
the wider lifecycle and concurrent cases still need hardware evidence.
Images and verified full-image ZIPs remain flat in `image_files`, preserving
earlier deliveries. No physical medium is written by the automated tests.

All checks above passed on both emulator profiles. The earlier application
suite also passes against this kernel: original syscall pointer checks,
RX/NX/kernel isolation, preemption, task I/O, timeout/owner cleanup, metadata,
sleep/wake and installed-ELF execution after fresh boots. All 47 delivered
ELFs, 25000 ELF parser mutations and eight disk corruption/profile checks pass.

The original private-memory release used a 134217728-byte image and an
880646-byte ZIP.
Image SHA-256:
`d45b5d37bd6d61bc7069ea9560f1ffc59256eb25447b1b7079a5e22b4b87150e`.
Kernel: 446196 bytes, reserved end `0x1d0000` below firmware DTB `0x200000`.
SHELL.ELF: 8094 bytes; MEMCHK.ELF: 4408; MEMDEMO.ELF: 1160. The full image
starts with empty v3 `/data` and public DEMO.BAK. Preserve any existing files,
including `/data/session.env`, using the established export/restore workflow
before reflashing if they need to be retained.

## Phase 36 File snapshots and shared views

`uos_vm_file` maps bytes from a readable, process-owned file descriptor into
the larger region arena. It accepts a byte offset and a length of up to
128 KiB. It fills the request beyond EOF and the unused final page bytes
with zeros. An offset past EOF is refused. The read leaves the descriptor
cursor where it was, and the snapshot remains usable after the descriptor
closes or the source file is removed. Writable private snapshots keep their
edits in memory. The region arena has four slots across the system and a
48-page mapped limit per process.

| Call | Result |
| --- | --- |
| `uos_vm_file` / 80 | Maps a read-only or read/write private snapshot and publishes a region token. |
| `uos_vm_protect` / 81 | Changes an entire mapped region between read-only and read/write, within the mapping's original permission ceiling. All region pages are NX. |
| `uos_vm_revoke` / 82 | The creator withdraws its direct child's pending grant or removes the child's active mapping. The creator keeps its mapping and contents. |
| `uos_vm_info` / 83 | Lists the caller's regions or those of a direct child. The child report omits tokens, addresses and file offsets. |

`vmstat` shows usage, current rights and permission ceilings. `vmstat PID`
shows a job owned by the shell. `mapcat PATH OFFSET LENGTH` sends a mapped
range to stdout in windows of up to 8 KiB and stops at EOF. It uses the
normal file descriptor API with its 64 KiB maximum file size. Omit the
offset and length to read the whole file. Use a pipe or file redirection
for binary output.

### Try the Phase 36 update on Pi

With the Pi off and the boot pendrive mounted as `D:\`, run the update from
the project folder in Windows PowerShell. Use the actual boot drive letter.

```powershell
$pkg = 'build/rpi5-header/OurOS-Pi5-header-phase36-file-mappings-boot-update.zip'
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory D:\ -Package $pkg
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/update-rpi5-boot.ps1 -BootDirectory D:\ -Package $pkg -Apply
```

Safely eject, boot the Pi, and run each command separately. `exit` switches
from `user:/$` to the monitor prompt.

```text
source -e /boot/VM36.OSH
mapcat /boot/LARGE.BIN 123 16001 | hash
exit
fileinfo
storagetest
datacheck
```

The script checks byte offsets, zero fill, permission ceilings and faults,
private writes, revocation during a blocked receive, and release on exec.
It also checks a mapped binary slice and EOF by their SHA-256 digests.
Expect two PASS lines from `VM36.OSH` and a `pipeline exit=0` for the
16,001-byte range. Its SHA-256 is
`0f61c14365ba386013f8492706f53654017d0796c34e5097494f8433ff1b939f`.
After `exit`, expect restored resources, zero open files, a storage read
PASS, and `matches_mounted=yes`.

`test-shell-qemu.ps1 -FileMappings` passed on Cortex-A53/EL1 and
Cortex-A76/EL2. It checked RAMFS, FAT32 and v5 extents, including a range
spanning two `mapcat` windows and a child receive interrupted by revocation.
Both runs reaped all 11 child processes and reported zero open files. The
Windows updater passed installation and rollback tests on a scratch boot
directory. The Pi passed both VM checks and matched the 16,001-byte hash.
It reaped all 10 child processes, closed all files, and verified v5
generation 41. [Pi capture](../proofs/pi5-file-mappings-2026-11-26.txt)

## Demand-paged boot file mappings

`uos_vm_boot_file` (syscall 107) reserves a private read-only, non-executable
mapping of a file on the mounted FAT32 `/boot` volume. It takes a readable
descriptor, a byte offset and a length. The file limit is 64 KiB and each
mapping can cover up to 128 KiB within the existing per-process region quota.
An offset past EOF is refused. The bytes beyond EOF and through the end of
the final page are zero.

Creation loads zero pages. The kernel loads individual pages on first read,
including when a system call reads a buffer backed by the mapping. Reading
pages leaves the original file cursor intact. Each mapping uses one entry in
the system-wide handle table to keep the source available after the original
descriptor closes. Unmap, exec and process exit release that entry and any
resident pages. `vmstat` reports the resident page count.

Run `run /boot/VMCHK.ELF lazy` for lifetime, bounds and permission checks.
`mapcat -l /boot/SHELL.ELF | hash` hashes bytes through the demand-paged API.
The original `mapcat` syntax and `uos_vm_file` still use eager snapshots.

## Static ELF segment permissions

`user/runtime/user-segmented.ld` emits separate page-aligned PT_LOAD
segments for code, read-only constants and writable globals. The writable
segment includes the zero-filled BSS tail. The smaller default script puts
constants alongside code and keeps writable pages separate.
[GNU ld program headers](https://sourceware.org/binutils/docs/ld/PHDRS.html)

`ELFCHK.ELF` checks initialized data, BSS across more than one page,
private globals, and reset of globals on exec. It checks the fault address
and permission fault code from a child that writes to read-only data and a
child that tries to execute from writable data. The QEMU suite runs it twice
alongside the legacy `HELLO.ELF` with default and write-back EL0 mappings.
Both `ELFCHK` runs passed on the Pi under `wb-user`.
[Pi 5 ELFCHK capture](../proofs/pi5-segmented-elf-2026-11-28.txt)

## Guarded stack growth

The process starts with 16 KiB at the top of a separate stack arena. It
can grow downward to 64 KiB, backed by zeroed private RW/NX
pages. An aligned user SP must be inside the stack bounds. Checked syscall
buffers can grow the active stack on first use. A write fault also permits a
bounded pre-indexed push displacement below the saved SP. The ceiling and
lower guard apply in both cases.
[Arm AArch64 procedure call standard](https://github.com/ARM-software/abi-aa/blob/main/aapcs64/aapcs64.rst#the-stack)

Growth stages one contiguous extension and publishes it through the
existing ASID invalidation path. Allocation or publication failure
releases the staged pages. Exec and process teardown reclaim all grown
pages. `STACKCHK.ELF` covers a push across the initial boundary, demand
growth through a checked file read, zero fill, the lower guard, the
saved-SP bound, NX and exec reset.

## Sparse translation tables

Each address space gets separately allocated root and middle tables, plus
one leaf for each populated 2 MiB range. A cold VM reservation consumes no
leaf table until it gains backing. Mapping changes stage a fresh sparse
tree, invalidate the process's ASID after every executing CPU has returned
to the kernel root, then publish the new tree and release the old one.
A failed allocation leaves the old tree and mappings intact.

The current per-process resident quotas still apply. A mapping update
needs enough free PMM pages to stage its replacement tree. Diagnostic
ELFs that use fixed stack addresses ship with the new build.

## Huge pages

Add `UOS_MAP_HUGETLB` to a private anonymous `uos_mmap` request for
2 MiB blocks. The length and any explicit address must be 2 MiB aligned.
The first fault allocates 512 aligned physical pages and installs one L2
descriptor. Protection changes and unmaps cover whole blocks. Fork copies
resident blocks, and the normal page budget accounts for all 512 pages.
Aligned kernel heap arenas can use L2 blocks and fall back to page tables
when contiguous backing is unavailable. QEMU ramfb reserves block-aligned
backing when the RAM map has room.

Transparent 2 MiB blocks are on by default (task 567; `thp off` turns them
off). A private anonymous read-write mapping of 2 MiB or more is placed
2 MiB-aligned. The first fault in a slot it covers whole maps one block
while free memory is above the high watermark. Reclaim and fork split
blocks back into pages, and idle time collapses fully populated slots.
`UOS_MAP_NOHUGE` opts a mapping out, like `MADV_NOHUGEPAGE`. Use it when a
program measures 4 KiB paging: OOMCHK's swap round trip counts evictions by
the free-page count, which a block would skew.

## Physical memory pressure

Under pressure, the VM broker uses a rotating second-chance scan of
private anonymous general mappings. Access flags separate active pages
from inactive candidates. The broker first tries LZ4-compressed RAM
slots (one per 256 managed pages and at least 64, in whole PMM pages), then disk slots
when disk swap is enabled; with disk swap it evicts up to 16 cold pages
per pass into consecutive slots written in one call (task 535). A user
page allocation leaves the general zone's last min-watermark pages to the
kernel, so writing pages to swap never runs out of memory itself.
General mappings remain charged against their quotas while evicted.
Faults restore the contents before publishing a valid leaf again.
ELF segments, legacy heap and stack mappings, shared/COW and file-backed
pages, and huge blocks are outside this reclaim pool.

`swapon /data/<new-file> [MIB]` exclusively creates and reserves a swap
file (default 8 slots, 32 KiB; at most 128 MiB and the volume's file size limit);
up to eight files add their slots to one swap space. It needs platform
entropy for boot-local keys. Every disk page is sealed with AES-128-GCM
under a per-boot key, a fresh nonce and its slot number; the nonce and
tag stay in RAM, so a read checks the whole page, and a file left by an
earlier boot holds only ciphertext under a key that no longer exists.
Compressed RAM slots are sealed under a second key once disk swap is on.
Swap files are not synced and are read past the page cache
(`KFILE_DIRECT`). `swapoff` restores live disk-backed pages before
removing every file and stays enabled if restoration fails. `swapinfo`
reports slot use, page-outs, page-ins, batched writes (`runs`), errors
and the last write error. `scripts/test-swap-qemu.py` runs a 768 MiB
working set in a 256 MiB guest.

If page reclaim leaves a general mapping fault short of physical pages,
the kernel stops one process and retries (task 536). Candidates are
foreground leaf processes and services not started critical
(`svc start -c` marks one critical). Each is scored by its memory (the
page-budget charge plus live heap pages and resident general-mapping
pages) in per mille of its allowance: its page limit, or all managed pages
without one. The highest score loses; equal scores favor the oldest PID.
The policy protects the requester, session roots, parents, pipeline
stages, critical services, and processes with dirty shared file mappings.
Each stop prints `OOM: stopped pid=.. path=.. reason=.. pages=..
allowance=.. score_permille=.. requester=..`, and `oominfo` repeats the
last victim. A process can watch for pressure: `UOS_NFD_PRESSURE_OPEN`
returns a descriptor that polls readable after any reclaim run, refused
user allocation or OOM stop since its last read, or while free memory is
below the low watermark, and a read returns a `uos_pressure_notice`
(`EAGAIN` when nothing happened). If the retry
cannot obtain backing, the requester is stopped and its resources are
released. Quota, permission, and file I/O failures follow their existing
error paths.

The exit record remains available to the parent with stop reason
`UOS_STOP_OOM` and status 137. `oominfo` shows pressure requests, selected
victims, unresolved requests and general pages recovered from victims.

`compactrun <0x physical address> <1..64 pages>` reserves an exact
general-RAM span in a monitor page slot. It can move unshared private
pages in quiesced service mappings while preserving their contents and
permissions. Compaction reserves every destination before changing a
mapping. If it encounters pinned pages or cannot reserve the destinations,
it leaves the original mappings in place. Release the reserved run with
`pagefree <slot>`. `compacttest` exercises relocation and data preservation.

## Shared memory objects

Processes share memory through shared memory objects (task 578,
[kernel/process/shm.c](../kernel/process/shm.c) and the object code in
[kernel/process/user_vm.c](../kernel/process/user_vm.c)). An object is a
set of zero-filled pages behind a numbered descriptor:

| Call | libc | Effect |
| --- | --- | --- |
| `UOS_NFD_SHM_OPEN` | `shm_open` | Open or create (`UOS_CREATE`, `UOS_EXCL`, `UOS_TRUNC`) a named object |
| `UOS_NFD_SHM_UNLINK` | `shm_unlink` | Remove a name; mappings and descriptors keep the object |
| `UOS_NFD_MEMFD` | `memfd_create` | Make an unnamed object |
| `UOS_NFD_SHM_TRUNCATE` | `ftruncate` | Set the size, up to 64 MiB |
| `UOS_NFD_FSTAT` | `fstat` | Report the size |

Names are `/` and up to 30 printable characters without another `/`, and
belong to their creator's user. There are 32 names. Map an object with
`mmap` (`UOS_MAP_NUMBERED`): every `MAP_SHARED` mapping, in any process
and across fork, uses the same physical page for an offset and never
copies it; `MAP_PRIVATE` copies on write. A read-only descriptor maps
only for reading. Touching a mapped page past the object's size stops the
process, and shrinking an object that is mapped returns `EBUSY`. libc
turns `MAP_SHARED | MAP_ANONYMOUS` into an unnamed object, so memory
mapped that way before `fork` is shared with the child.

Futex words in an object are keyed by the object and offset, so
process-shared mutexes and condition variables work between processes. A
robust mutex (`pthread_mutexattr_setrobust`) uses the kernel's PI mutex,
which now also works inside shared memory objects: when the owning process
exits, a waiter gets `EOWNERDEAD`, or, with nobody waiting, the next
locker does. The new owner calls `pthread_mutex_consistent` before
unlocking; otherwise the mutex becomes `ENOTRECOVERABLE`.

`scripts/test-shm-qemu.py` runs `SHMCHK.ELF` on four CPUs: 18 cases for
names, sizes, bounds, private copies, read-only descriptors, unlink,
memfd and shared anonymous memory, a shared condition variable and robust
mutexes with and without a waiter; then a child streams 1 GiB through a
1 MiB ring to its parent (2.2 s, 459 MiB/s locally), with about 12,500
futex calls and no data copied by the kernel.

## Shared word waits

`uos_futex_wait` and `uos_futex_wake` are the runtime names for the
same ABI as `uos_word_wait` and `uos_word_wake`. The kernel queues
waiters in arrival order under the word's backing identity and offset.

`uos_word_wait(word, expected, timeout_ms)` compares an aligned 32-bit
word and sleeps when it matches. The compare and enqueue are serialized
with wake and revocation. A changed value returns `UOS_EAGAIN`. A matching
value with zero timeout or a wait that runs out of time returns
`UOS_ETIMEDOUT`. The timeout limit is 10,000 ms. A pending or delivered
signal interrupts the wait with `UOS_EINTR` and remains available through
`uos_signal_wait`. A revoked mapping returns `UOS_EFAULT`.

`uos_word_wake(word, count)` wakes up to `count` matching waiters and
returns the number woken. Use a release store before waking and reload
the shared predicate with acquire ordering after the wait. A successful
wake makes the waiter runnable even if the word still holds the original
value.

Both calls accept anonymous regions created by `uos_vm_create` and
file-backed `UOS_MAP_SHARED` mappings. Waiting requires a readable
mapping and waking requires a writable mapping. File aliases match by
file object and byte offset, so they can use different virtual addresses.
The word must fit within the file's data. A process with joinable threads
can also wait on private writable mappings and read-only data within its
address space. Private wait keys use the address space and virtual address.
Removing read access or unmapping a range wakes affected waiters with
`UOS_EFAULT`. Inaccessible and misaligned words return the same error.

`ps` reports blocked callers as `word-wait`. Cancellation and process
exit remove their deadlines. `WORDCHK.ELF` checks alias matching, wake
limits, timeouts, signals, revocation and cleanup.

`uos_mutex.h` provides a mutex that acquires an uncontended lock in EL0
and parks contending threads with futex waits. Use storage that supports
atomic read-modify-write, such as an EL0 heap page under `wb-user`.
