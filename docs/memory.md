# Physical memory discovery and pages

The PMM maintains free lists for orders 0 through 10 in each memory pool
and in general RAM. A nonempty-order mask selects one list in constant time
for a single page or a naturally aligned power-of-two block. Splits and
coalescing visit at most ten levels. Free blocks stay within their original
RAM extent and pool. Allocated pages still support the existing reference
counting and partial release APIs.

Exact-length runs and constrained address-window searches use the occupancy
bitmap and remove the selected interval from its buddy lists. `meminfo`
prints the `PMM arena`. `memmap` lists `reason=physical page allocator`.
The arena reserves the 1 MiB occupancy bitmap and eight bytes of link space
per whole firmware-described RAM page below the 32 GiB cap, rounded up to
a page. Physical address holes consume bitmap bits and have no link entries.

The host memory suite replays a fixed 65,536-operation allocation/free trace
against both the buddy allocator and a bitmap baseline. It reports elapsed
time, allocation failures, free runs, and the largest contiguous free run.
Additional tests cover all orders, checkerboard fragmentation, exact runs
across buddy blocks, high memory, pool isolation and reservation boundaries.
The Pi captures below document the earlier bitmap allocator.

## Per-CPU page magazines

`smpstart` activates the magazines when their CPU-only metadata is mapped
write-back. Each CPU has eight entries. Its ordinary single-page allocation
and free hits update only its entries with local IRQs masked. Refills take
the shared PMM lock and acquire up to four pages from the buddy allocator.
The uncached profile and profiles with uncached CPU-only metadata use the
shared PMM path.

The buddy bitmap reserves cached pages until the PMM reclaims them. Exact
allocation windows reclaim cached pages inside the window and retry before
reporting a miss. A free from another CPU goes through the buddy allocator.
Retaining a live page for sharing also detaches it from the magazine. Parking
drains the selected worker's cache. `smpstop` drains verified offline workers
and the boot CPU. Outstanding allocations keep their usual owners.

`pcpinfo` shows per-CPU hits, refills, cached pages and reclaimed pages.
`pcptest` checks duplicate-free rejection and reclaim for an exact window.
`meminfo` counts cached pages as free and reports them separately. Its peak
PMM reservation includes pages held for refills. `pagezone` reports contiguous
runs available in the buddy allocator.

The QEMU `-PageMagazines` suite checks all four CPU fast paths, exact-window
reclaim, worker park and shutdown, restored PMM counts and the uncached
fallback.

## Monitor commands

| Command | Behaviour |
| --- | --- |
| `meminfo` | Firmware-described RAM, managed/free/allocated pages and excluded bytes |
| `memmap` | RAM banks and each recorded reservation with its reason |
| `pagealloc` | Allocate one physical page into the first free monitor slot (0..15) |
| `pagefree <slot>` | Release a page owned by that slot; reject invalid or already freed slots |
| `pagetest` | Allocate four pages, write/read distinct full-page patterns, release them and check counts |

`meminfo` now shows reported, managed, free, allocated and unavailable memory in
decimal **MB** (1,000,000 bytes) and binary **MiB** (1,048,576 bytes), to three
truncated decimal places. Exact byte/page counters remain below those summaries.
The captured board describes 8,585,740,288 bytes: **8585.740 MB (8188.000 MiB)**,
with **7516.192 MB (7168.000 MiB)** initially managed. The conservative reservation
window explains the difference; it is not all missing or consumed application RAM.

`pagealloc` returns a physical address and does not zero the page. The monitor
does not allow arbitrary addresses to be freed. `pagetest` touches only pages
it acquired and preserves the monitor's other outstanding allocations.

Suggested hardware test after installing the rebuilt header image:

```text
meminfo
memmap
pagetest
pagealloc
pagealloc
meminfo
pagefree 0
pagefree 0
pagefree 1
meminfo
```

Expect `Memory: ready`, two additional allocated pages after the allocations,
rejection of the repeated free, and the original free-page count after both pages
are released. The heap-backed RAMFS boot files now share two pages, so the
allocated count changes from 2 to 4 and returns to 2 in an otherwise idle boot.
`pagetest` should print `PASS: four distinct pages written/read/freed; counters restored.`
Save the complete serial log, especially the map if allocation is disabled.

## What is discovered and protected

`kernel/memory/fdt_memory.c` accepts DTB v17-compatible headers with bounded
sections, a terminated reservation block, 1- or 2-cell root addresses/sizes,
multiple enabled memory banks and multiple reg tuples. Overlapping RAM reports
are merged before counting. It reads:

- The DTB memory reservation block.
- Enabled fixed `/reserved-memory` child ranges, including no-map/reusable ones.
- Chosen initrd start/end, when both are present and valid.
- Dynamic reserved-memory requests with alloc-ranges: the entire allowed window
  is conservatively excluded. A request without a bounded window disables the
  allocator instead of silently treating the region as available.

`boot_memory.c` additionally protects the kernel image footprint (including BSS,
stack and allocator bitmap), the DTB's full advertised size, and the first 2 MiB
of the lowest RAM bank as an early firmware/boot guard. Reservations may overlap;
their excluded bytes are counted once through subtraction from the RAM banks.

Pi's DT template contains a dynamic CMA request with a low-memory alloc-ranges
window. Excluding its whole window may withhold much more than the requested
CMA size; this is deliberate until dynamic contiguous reservations are planned
properly. A small board can therefore have no allocatable pages. `memmap` makes
that exclusion visible. We do not claim that every byte of installed RAM is free.

The implementation follows the [DTB format](https://devicetree-specification.readthedocs.io/en/stable/flattened-format.html)
and [memory node requirements](https://devicetree-specification.readthedocs.io/en/stable/devicenodes.html).
This is a memory-only reader, independent of the existing QEMU UART/clock reader.
It is not a general bus translation or peripheral discovery library.

## Allocator limits

- Physical addresses below **32 GiB**, with buddy orders capped at 10.
- RAM beyond the limit is reported in described RAM but remains unavailable.
- Only whole 4 KiB pages within declared RAM and outside every reservation are managed.
- Up to 16 RAM tuples before merging, 64 reservations and 128 usable extents.
- The allocator rejects reserved, unaligned, out-of-range and already freed pages.
- Invalid/unsupported DT structure or exceeded capacities disable allocation;
  the UART monitor remains available to report the problem.
- Kexec-style usable-memory restrictions and translated/nested reserved-memory
  layouts are rejected instead of being ignored.

The boot allocator reserves the PMM workspace in a single RAM bank. The
workspace is excluded from the pages the PMM manages.

## Build and verification

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-memory.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target virt
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build.ps1 -Target handoff-test
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/test-qemu.ps1 -Handoff
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/image-rpi5.ps1 -Console header
```

Host tests use native MSYS2 GCC and Win32 guard pages. They exercise cell widths,
multiple/high RAM banks, overlaps, reservations, dynamic windows, initrd,
arithmetic overflow, unsupported translations, capacity limits, every truncation,
5000 mutations, allocation uniqueness/exhaustion/reuse and invalid frees.
Reference QEMU and pinned Pi DTBs are parsed when available; a Pi template is
not a measurement of the board's actual RAM. QEMU tests write/read/free pages
and verify balanced counters on A53/A76 and EL1/EL2 handoff configurations.

Before replacing the local image, the previous hardware-observed image was
preserved as `build/rpi5-header/OurOS-Pi5-header-boot-verified.img` with its
checksum and manifest. That baseline does not include these new memory features.
