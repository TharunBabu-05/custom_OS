# Write-back heap and DMA pools

The default boot uses the existing non-cacheable RAM profile. Add
`ouros.cache=wb` once to firmware boot arguments to select the test profile.
On Pi 5, the argument goes on the existing `CMDLINE.TXT` line. `image-rpi5.ps1
-WriteBack` generates a full image with the argument set. A boot-file update
preserves an existing `CMDLINE.TXT`.

The test profile enables the D-cache on the boot CPU and started workers.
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
and DMA pools keep their previous attributes. The profile remains opt-in.

The loader completes its stores to NC executable backing and broadcasts
instruction invalidation to the inner-shareable domain before dispatch.
The local `ISB` and the workers' context entry synchronize instruction
fetch on each executing CPU. A future write-back EL0 image arena also needs
a data-cache clean to the point of unification before invalidation.
[Arm multicore instruction synchronization](https://developer.arm.com/community/arm-community-blogs/b/architectures-and-processors-blog/posts/caches-self-modifying-code-working-with-threads)

`cacheinfo` reports `D-cache=on I-cache=on`, and `mmuinfo` shows the
`Normal-WB EL1 RO executable` text range. Both four-core QEMU profiles
passed mapping protection, multi-image exec, DMA pool and v5 remount
checks. The new profile awaits physical Pi verification. Use
`ouros.cache=wb` on the same kernel for a Pi comparison run before quoting
performance changes.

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
