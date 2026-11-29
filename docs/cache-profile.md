# Write-back heap and DMA pools

## Default profile

Without an `ouros.cache=` boot argument, OurOS now selects the `wb-user`
profile described below: write-back kernel text, heap and EL0 memory with
the instruction and data caches on, plus separate non-cacheable DMA pools.
The boot log prints `Cache: default write-back profile`. Each profile falls
back to the next smaller one, and finally to the uncached profile, when its
pools cannot be reserved.

| Boot argument | Profile |
| --- | --- |
| none | `wb-user` (default) |
| `ouros.cache=wb-user` | Write-back EL0, kernel text, heap and CPU-only staging; I/D caches on |
| `ouros.cache=wb-text` | Write-back kernel text and heap; I/D caches on |
| `ouros.cache=wb` | Write-back heap; D-cache on, I-cache off |
| `ouros.cache=nc`, an unknown value, or a duplicate key | Normal-NC RAM; both caches off |

On Pi 5, the argument goes on the existing `CMDLINE.TXT` line. A boot-file
update preserves an existing `CMDLINE.TXT`, so a drive with no cache argument
boots the default after updating. To return to the earlier uncached boot,
add `ouros.cache=nc` to that line. `image-rpi5.ps1 -Uncached` builds a full
image with `nc`, and `-WriteBack` builds one with the heap-only `wb` test
profile. The sections below describe each profile in the order it was added.

## Write-back heap

`ouros.cache=wb` enables the D-cache on the boot CPU and started workers.
It reserves 128 pages for the kernel heap and 128 separate non-cacheable
pages for device DMA. Pool pages count in PMM statistics and are available
only through the selected pool allocator. The PMM places the DMA pool below
4 GiB and drivers additionally check their reachable bus window. Both pools
avoid firmware reservations, the kernel, bitmap, DTB and framebuffer. The
default profile is selected if either pool cannot be reserved.

Only CPU heap pages and the RP1 test scratch have Normal-WB mappings in the
test profile. Heap objects include RAMFS file data and VFS allocations.
Normal allocations, user memory, page tables, CPU startup data and
framebuffer scanout retain Normal-NC attributes. The instruction cache
stays off. [Arm memory aliasing and cacheability](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/Armv8-A%20memory%20model%20guide.pdf?revision=58b1dd0a-3800-4218-b21a-f95a0332034c)

## Kernel text cache

`ouros.cache=wb-text` selects the write-back heap profile and also maps the
immutable kernel text as inner/outer write-back, EL1 read-only executable.
The boot CPU and each secondary verify both cache-enable bits. Kernel data
outside the heap arena, EL0 backing pages, page-table walks, framebuffer
and DMA pools keep their previous attributes. It was introduced as an opt-in profile; `wb-user` now builds on it as the default.

The loader completes its stores to NC executable backing and broadcasts
instruction invalidation to the inner-shareable domain before dispatch.
The local `ISB` and the workers' context entry synchronize instruction
fetch on each executing CPU.
[Arm multicore instruction synchronization](https://developer.arm.com/community/arm-community-blogs/b/architectures-and-processors-blog/posts/caches-self-modifying-code-working-with-threads)

`cacheinfo` reports `D-cache=on I-cache=on`, and `mmuinfo` shows the
`Normal-WB EL1 RO executable` text range. Both four-core QEMU profiles
passed mapping protection, multi-image exec, DMA pool and v5 remount
checks. The Pi 5 booted the SanDisk USB drive into the shell after the USB
port wait update. Read-only storage passed and both existing v5 banks
validated. [Pi 5 kernel text cache capture](../proofs/pi5-cached-text-usb-2026-11-28.txt)

## EL0 cache

`ouros.cache=wb-user` adds a dedicated 1,024-page (4 MiB) arena for ELF
segments, user stacks, heap pages, and anonymous and shared VM backing.
The kernel identity mapping is EL1 read/write and execute-never. Every EL0
mapping of those pages uses the same inner-shareable Normal-WB attributes,
with permissions derived from the existing image and VM policy. Page tables
and device DMA buffers continue to use Normal-NC.

The loader cleans each write-back executable page to the point of unification
before shared instruction invalidation and dispatch. The PMM excludes the
arena from ordinary and DMA allocations. If the arena cannot be reserved
at boot, OurOS uses `wb-text` when its pools are available. `cacheinfo`
reports the actual profile and the free page count.

The default profile also maps a dedicated, page-aligned CPU-only BSS
section as Normal-WB and execute-never. The ELF/file staging buffer and
the software staging area for process images and page tables live there.
The live page tables, DMA buffers, regular kernel globals and scanout
keep their existing mappings. `cacheinfo` reports the section as
`CPU-only BSS WB`. In smaller profiles it reports `CPU-only BSS NC`.

The four-core Cortex-A53 and Cortex-A76 QEMU runs passed concurrent ELF
execution, exec replacement, heap allocation, demand paging, shared memory,
TLB changes, and storage while checking that all backing pages return to
the pool. The Pi 5 passed a mixed SMP application batch, demand paging,
shared memory and cached RP1 DMA, then reported all 1,024 EL0 pages free.
Workload timings for `wb-user` are pending.
[Pi 5 EL0 cache capture](../proofs/pi5-cached-user-2026-11-28.txt)

| Device path | Memory and ownership |
| --- | --- |
| Pi xHCI storage and accessory tests | Rings, descriptors and transfer buffers use contiguous NC pool pages. The driver checks resource ownership, bus reachability and mapping attributes before publishing DMA addresses. |
| RP1 GEM | Descriptor and frame buffers use the NC pool, including wired background sessions. The driver checks the 32-bit bus limit and releases its page after verified controller cleanup. |
| RP1 DMA diagnostic | The default test workspace stays NC. The `cached` workspace has its own WB page. It cleans and invalidates before submission, and invalidates after verified device completion or quiescence. Unverified quiescence retains the workspace and claims until reboot. |
| Pi firmware mailbox and QEMU virtio block | Static NC buffers retain the original backing and lifetime. |
| QEMU xHCI | Uses the DMA pool in the WB profile and a reserved NC workspace in the default profile. |
| Pi SDIO Wi-Fi and microSD reads | The implemented transports use programmed I/O through controller registers. |

`cacheinfo` shows the active cache bits and each pool's free page count.
`cachebench` times the same aligned copy from NC and WB scratch pages,
verifies the results, confirms that WB scratch fails the DMA buffer check,
and returns both allocations. Native tests cover exhaustion, reachable
ranges, malformed reservations and page attributes. The QEMU cache suite
boots the profile, runs SMP memory checks, checks live xHCI pool ownership,
writes a v5 marker, and verifies it after reopening the disk. The Pi passed
both RP1 DMA modes, GEM loopback, USB reads and a v5 bank check with this
profile. Its 512 KiB copy took 774,544 ticks from NC scratch and 771,615
ticks from WB scratch. Physical writes, power-cut recovery, and end-to-end
Ethernet and Wi-Fi transfers under this profile are pending.
[Write-back heap capture](../proofs/pi5-writeback-heap-2026-11-28.txt)

## Bulk copies and page clearing

Kernel `memcpy` and `memset` use aligned integer register pairs for whole
32-byte groups, then handle any tail with word and byte accesses. The
segmented libc build uses paired NEON loads and stores for large aligned
EL0 requests when the process capability query advertises FP/SIMD.
`run /boot/LIBCCHK.ELF` checks the bulk path, unaligned fallback and guard
bytes.

The page allocator's clearing helper uses `DC ZVA` for owned, aligned
Normal-WB pages when the data cache is enabled and the CPU exposes a
usable block size in `DCZID_EL0`. Demand-zero allocations use the same
helper. The ordinary store path covers NC pages and disabled or unavailable
cache zeroing. `membench` checks the NC path. `cachebench` reports
`zero_block` and verifies that both neighboring pages retain their contents.
