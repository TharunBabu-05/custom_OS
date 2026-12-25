#include "platform_boot.h"
#include "console.h"
#include "mmu.h"
#include "framebuffer.h"
#include "hardening.h"
extern unsigned char __kernel_start[], __kernel_end[];
static struct memory_map boot_map;
static const char *status = "not initialized";
static bool map_valid;
static uint64_t pmm_address;
static size_t pmm_bytes;
void memory_boot_init(uintptr_t dtb, const char *board, uint64_t console, bool cache_requested, bool cache_user)
{
    /* Firmware-provided pointer is trusted to reference readable RAM. The
     * reader bounds every DTB section against this 2 MiB early-boot contract. */
    bool have_dtb = dtb && !(dtb & 7) && fdt_read_boot_memory((const void *)dtb, 0x200000, &boot_map);
    if (!have_dtb) {
#ifdef OUROS_RPI_ZERO2W
        if (dtb) {
            status = "invalid or unsupported DTB memory/reservations; allocator disabled";
            return;
        }
        boot_map =
            (struct memory_map){.ram = {{0, 0x1c000000ULL}}, .ram_count = 1, .ram_bytes = 0x1c000000ULL, .dtb_size = 0};
#else
        status = "invalid or unsupported DTB memory/reservations; allocator disabled";
        return;
#endif
    }
    uint64_t kernel_start = (uintptr_t)__kernel_start, kernel_end = (uintptr_t)__kernel_end;
    uint64_t first = boot_map.ram[0].base, guard = boot_map.ram[0].size;
    if (guard > 0x200000) { guard = 0x200000; }
    if (kernel_end <= kernel_start || !memory_reserve(&boot_map, first, guard, "boot guard (first 2 MiB)") ||
        !memory_reserve(&boot_map, kernel_start, kernel_end - kernel_start, "kernel/BSS/stack") ||
        (have_dtb && !memory_reserve(&boot_map, dtb, boot_map.dtb_size, "DTB"))) {
        status = "boot reservation limit or overflow; allocator disabled";
        return;
    }
#ifdef OUROS_KASAN_FULL
    /* The compiler writes stack shadow at a fixed offset, so the shadow of
     * the first RAM bank must sit right above the image (task 565). */
    uint64_t kasan = hardening_kasan_bytes(boot_map.ram[0].size);
    bool dtb_clear = !have_dtb || dtb + boot_map.dtb_size <= KASAN_SHADOW_BASE || dtb >= KASAN_SHADOW_BASE + kasan;
    if (first != KASAN_RAM_BASE || boot_map.ram[0].size < KASAN_SHADOW_BASE - KASAN_RAM_BASE + kasan ||
        kernel_end > KASAN_SHADOW_BASE || !dtb_clear ||
        !memory_reserve(&boot_map, KASAN_SHADOW_BASE, kasan, "KASAN shadow")) {
        status = "KASAN shadow needs the first RAM bank at 0x40000000 and free RAM above the image and DTB; "
                 "allocator disabled";
        return;
    }
    hardening_kasan_init(boot_map.ram[0].size);
#endif
    const struct platform_boot handoff = {
        .profile = board,
        .firmware = have_dtb ? "firmware-fdt" : "board-default",
        .console_bus = "mmio",
        .console_address = console,
        .media = "deferred",
        .table_kind = have_dtb ? "fdt" : "none",
        .table = {have_dtb ? dtb : 0, boot_map.dtb_size},
        .memory = &boot_map};
    if (!platform_boot_valid(&handoff)) {
        status = "invalid normalized boot context";
        return;
    }
    platform_boot_report(console_write, &handoff);
    platform_device_report(console_write, "mmio", console, 0x41, 0x11, "pl011");
    if (have_dtb) { framebuffer_boot_init((const void *)dtb, boot_map.dtb_size, &boot_map); }
    map_valid = true;
    pmm_bytes = memory_pmm_workspace_bytes(&boot_map);
    if (!memory_claim_pmm(&boot_map, &pmm_address)) {
        status = "no safe RAM arena for page allocator; allocator disabled";
        return;
    }
    if (cache_requested && !memory_claim_cache_pools(&boot_map)) {
        console_write("Write-back profile unavailable: could not reserve both pools. Using default RAM profile.\n");
    } else if (cache_user && !memory_claim_user_pool(&boot_map)) {
        console_write("EL0 cache pool unavailable. Using the kernel text and heap cache profile.\n");
    }
    if (!pages_init(&boot_map, (void *)(uintptr_t)pmm_address, pmm_bytes)) {
        status = "unsupported or exhausted usable RAM; allocator disabled";
        return;
    }
    status = "ready";
}
void memory_print_info(void)
{
    console_write("Memory: ");
    console_write(status);
    console_write("\n");
    if (!map_valid) { return; }
    struct page_stats s = pages_stats();
    console_write("Reported RAM: ");
    console_memory_size(boot_map.ram_bytes);
    console_write("\nManaged RAM:  ");
    console_memory_size(s.managed_pages * PAGE_SIZE);
    console_write("\nFree RAM:     ");
    console_memory_size(s.free_pages * PAGE_SIZE);
    console_write("\nAllocated:    ");
    console_memory_size(s.allocated_pages * PAGE_SIZE);
    console_write("\nUnavailable:  ");
    console_memory_size(boot_map.ram_bytes - s.managed_pages * PAGE_SIZE);
    console_write("\nMB=1,000,000 bytes; MiB=1,048,576 bytes (fractions truncated).\n");
    console_write("DTB RAM banks=");
    console_u64(boot_map.ram_count);
    console_write(" bytes=");
    console_u64(boot_map.ram_bytes);
    console_write(" (firmware-described, not free memory)\n");
    console_write("page_size=4096 address_limit_bytes=");
    console_u64(PMM_ADDRESS_LIMIT);
    console_write("\nPMM arena=");
    console_hex(pmm_address);
    console_write(" bytes=");
    console_u64(pmm_bytes);
    console_write(" (reserved outside kernel image)");
    console_write("\nmanaged_pages=");
    console_u64(s.managed_pages);
    console_write(" free_pages=");
    console_u64(s.free_pages);
    console_write(" allocated_pages=");
    console_u64(s.allocated_pages);
    console_write("\nmagazine_cached_pages=");
    console_u64(s.cached_pages);
    console_write("\npeak_allocated_pages=");
    console_u64(s.peak_allocated_pages);
    console_write(" exhausted_allocations=");
    console_u64(s.exhausted_allocations);
    console_write("\nmanaged_bytes=");
    console_u64(s.managed_pages * PAGE_SIZE);
    console_write(" unavailable_bytes=");
    console_u64(boot_map.ram_bytes - s.managed_pages * PAGE_SIZE);
    console_write(" (reservations, alignment, address limit)\n");
    console_write("usable_ranges=");
    console_u64(s.usable_ranges);
    console_write(" reservations=");
    console_u64(boot_map.reserved_count);
    console_write("\nPMM pages include the page-backed kernel heap; use heapinfo. MMU ");
    console_write(mmu_enabled() ? "on.\n" : "off; mmuinit enables protection.\n");
}
bool memory_boot_map(struct memory_map *out)
{
    if (!out || !map_valid || !pages_stats().ready) { return false; }
    *out = boot_map;
    return true;
}
void memory_print_zones(void)
{
    for (unsigned i = 0; i < PAGE_ZONE_COUNT; ++i) {
        struct page_zone_info info;
        if (!page_zone_info((enum page_zone)i, &info)) {
            console_write("Memory zones unavailable.\n");
            return;
        }
        console_write("Memory zone v1 ");
        console_write(i == PAGE_ZONE_DMA32 ? "dma32" : "high");
        console_write(" ram_pages=");
        console_u64(info.ram_pages);
        console_write(" reserved_pages=");
        console_u64(info.reserved_pages);
        console_write(" managed_pages=");
        console_u64(info.managed_pages);
        console_write(" free_pages=");
        console_u64(info.free_pages);
        console_write(" magazine_pages=");
        console_u64(info.cached_pages);
        console_write("\n");
    }
}
void memory_print_map(void)
{
    if (!map_valid) {
        memory_print_info();
        return;
    }
    for (unsigned i = 0; i < boot_map.ram_count; ++i) {
        console_write("RAM base=");
        console_hex(boot_map.ram[i].base);
        console_write(" bytes=");
        console_u64(boot_map.ram[i].size);
        console_write("\n");
    }
    for (unsigned i = 0; i < boot_map.reserved_count; ++i) {
        console_write("RESERVED base=");
        console_hex(boot_map.reserved[i].range.base);
        console_write(" bytes=");
        console_u64(boot_map.reserved[i].range.size);
        console_write(" reason=");
        console_write(boot_map.reserved[i].reason);
        console_write("\n");
    }
}
bool memory_page_test(void)
{
    uint64_t addresses[4] = {0};
    unsigned count = 0;
    struct page_stats before = pages_stats();
    if (!before.ready) {
        console_write("Page test unavailable: allocator disabled.\n");
        return false;
    }
    bool good = true;
    for (; count < 4; ++count) {
        if (!page_alloc(&addresses[count])) {
            good = false;
            break;
        }
    }
    /* Touch only pages acquired by this test. Patterns differ across pages
     * and offsets to detect overlapping allocation and basic RAM corruption. */
    for (unsigned i = 0; i < count; ++i) {
        volatile uint64_t *page = (volatile uint64_t *)(uintptr_t)addresses[i];
        for (unsigned j = 0; j < PAGE_SIZE / 8; ++j) { page[j] = 0x6f75726f73000000ULL ^ addresses[i] ^ j; }
    }
    for (unsigned i = 0; i < count; ++i) {
        volatile uint64_t *page = (volatile uint64_t *)(uintptr_t)addresses[i];
        for (unsigned j = 0; j < PAGE_SIZE / 8; ++j) {
            if (page[j] != (0x6f75726f73000000ULL ^ addresses[i] ^ j)) { good = false; }
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!page_free(addresses[i])) { good = false; }
    }
    struct page_stats after = pages_stats();
    good = good && after.free_pages == before.free_pages && after.allocated_pages == before.allocated_pages;
    console_write(
        good ? "PASS: four distinct pages written/read/freed; counters restored.\n" : "FAIL: physical page test.\n");
    return good;
}
