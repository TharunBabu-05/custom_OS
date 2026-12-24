#include "platform_boot.h"
/* Native tests use Win32 guard pages only in the host test executable. */
#include "host_assert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "memory.h"
enum { TEST_RAM_PAGES = 65536 };
static uint64_t workspace[(PMM_BITMAP_BYTES + TEST_RAM_PAGES * PMM_FRAME_BYTES) / 8];
#define INIT(map) pages_init((map), workspace, sizeof(workspace))

void *ouros_memcpy(void *destination, const void *source, size_t count);
void *ouros_memmove(void *destination, const void *source, size_t count);
void *ouros_memset(void *destination, int value, size_t count);

static void memory_helpers(void)
{
    _Alignas(8) unsigned char source[144], target[144], expected[144];
    for (size_t i = 0; i < sizeof(source); ++i) { source[i] = (unsigned char)(i * 31); }
    for (size_t dst = 0; dst < 8; ++dst) {
        for (size_t length = 0; length <= 128; ++length) {
            memset(target, 0xa5, sizeof(target));
            memset(expected, 0xa5, sizeof(expected));
            int value = length & 1 ? 0x163 : -47;
            memset(expected + dst, value, length);
            assert(ouros_memset(target + dst, value, length) == target + dst);
            assert(!memcmp(target, expected, sizeof(target)));
            for (size_t src = 0; src < 8; ++src) {
                memset(target, 0xa5, sizeof(target));
                memset(expected, 0xa5, sizeof(expected));
                memcpy(expected + dst, source + src, length);
                assert(ouros_memcpy(target + dst, source + src, length) == target + dst);
                assert(!memcmp(target, expected, sizeof(target)));
                memcpy(target, source, sizeof(target));
                memcpy(expected, source, sizeof(expected));
                memmove(expected + dst, expected + src, length);
                assert(ouros_memmove(target + dst, target + src, length) == target + dst);
                assert(!memcmp(target, expected, sizeof(target)));
            }
        }
    }

    SYSTEM_INFO sys;
    GetSystemInfo(&sys);
    size_t page = sys.dwPageSize;
    unsigned char *area = VirtualAlloc(NULL, page * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(area && page > 128);
    unsigned char *src_end = area + page, *dst_end = area + page * 3;
    DWORD old;
    assert(VirtualProtect(src_end, page, PAGE_NOACCESS, &old));
    assert(VirtualProtect(dst_end, page, PAGE_NOACCESS, &old));
    for (size_t i = 1; i <= page; ++i) { src_end[-(ptrdiff_t)i] = (unsigned char)(i * 17); }
    for (size_t length = 0; length <= 96; ++length) {
        assert(ouros_memset(dst_end - length, 0xc3, length) == dst_end - length);
        for (size_t i = 0; i < length; ++i) { assert((dst_end - length)[i] == 0xc3); }
        assert(ouros_memcpy(dst_end - length, src_end - length, length) == dst_end - length);
        if (length) { assert(!memcmp(dst_end - length, src_end - length, length)); }
    }
    assert(ouros_memcpy(dst_end - page, area, page) == dst_end - page);
    assert(!memcmp(dst_end - page, area, page));
    assert(VirtualFree(area, 0, MEM_RELEASE));
    puts("PASS: memory helpers cover every alignment, small length, fill conversion and protected page ends.");
}

struct builder {
    unsigned char bytes[65536], structure[32768], strings[8192];
    size_t pos, names;
    struct memory_range reservations[8];
    unsigned reserved;
};
static struct builder b;
static void put32(unsigned char *p, uint32_t n)
{
    p[0] = (unsigned char)(n >> 24);
    p[1] = (unsigned char)(n >> 16);
    p[2] = (unsigned char)(n >> 8);
    p[3] = (unsigned char)n;
}
static void word(uint32_t n)
{
    assert(b.pos + 4 < sizeof(b.structure));
    put32(b.structure + b.pos, n);
    b.pos += 4;
}
static void begin(const char *name)
{
    word(1);
    size_t n = strlen(name) + 1;
    memcpy(b.structure + b.pos, name, n);
    b.pos += n;
    while (b.pos & 3) { b.structure[b.pos++] = 0; }
}
static void end(void) { word(2); }
static void property(const char *name, const void *value, size_t n)
{
    word(3);
    word((uint32_t)n);
    word((uint32_t)b.names);
    size_t z = strlen(name) + 1;
    assert(b.names + z < sizeof(b.strings));
    memcpy(b.strings + b.names, name, z);
    b.names += z;
    if (n) {
        assert(b.pos + n < sizeof(b.structure));
        memcpy(b.structure + b.pos, value, n);
        b.pos += n;
    }
    while (b.pos & 3) { b.structure[b.pos++] = 0; }
}
static void u32(const char *name, uint32_t value)
{
    unsigned char p[4];
    put32(p, value);
    property(name, p, 4);
}
static void u64(const char *name, uint64_t value)
{
    unsigned char p[8];
    put32(p, (uint32_t)(value >> 32));
    put32(p + 4, (uint32_t)value);
    property(name, p, 8);
}
static void string(const char *name, const char *value) { property(name, value, strlen(value) + 1); }
static void reg(const char *name, unsigned ac, unsigned sc, uint64_t base, uint64_t size)
{
    unsigned char p[16];
    unsigned at = 0;
    if (ac == 2) {
        put32(p + at, (uint32_t)(base >> 32));
        at += 4;
    }
    put32(p + at, (uint32_t)base);
    at += 4;
    if (sc == 2) {
        put32(p + at, (uint32_t)(size >> 32));
        at += 4;
    }
    put32(p + at, (uint32_t)size);
    at += 4;
    property(name, p, at);
}
static void start(unsigned ac, unsigned sc)
{
    memset(&b, 0, sizeof(b));
    begin("");
    u32("#address-cells", ac);
    u32("#size-cells", sc);
}
static void memory(unsigned ac, unsigned sc, uint64_t base, uint64_t size)
{
    begin("memory@0");
    string("device_type", "memory");
    reg("reg", ac, sc, base, size);
    end();
}
static void reserved_start(unsigned ac, unsigned sc)
{
    begin("reserved-memory");
    u32("#address-cells", ac);
    u32("#size-cells", sc);
    property("ranges", NULL, 0);
}
static size_t finish(void)
{
    end();
    word(9);
    uint32_t ro = 40, so = ro + (b.reserved + 1) * 16, no = so + (uint32_t)b.pos, total = no + (uint32_t)b.names;
    assert(total < sizeof(b.bytes));
    memset(b.bytes, 0, total);
    put32(b.bytes, 0xd00dfeed);
    put32(b.bytes + 4, total);
    put32(b.bytes + 8, so);
    put32(b.bytes + 12, no);
    put32(b.bytes + 16, ro);
    put32(b.bytes + 20, 17);
    put32(b.bytes + 24, 16);
    put32(b.bytes + 32, (uint32_t)b.names);
    put32(b.bytes + 36, (uint32_t)b.pos);
    for (unsigned i = 0; i < b.reserved; ++i) {
        unsigned char *p = b.bytes + ro + i * 16;
        put32(p, (uint32_t)(b.reservations[i].base >> 32));
        put32(p + 4, (uint32_t)b.reservations[i].base);
        put32(p + 8, (uint32_t)(b.reservations[i].size >> 32));
        put32(p + 12, (uint32_t)b.reservations[i].size);
    }
    memcpy(b.bytes + so, b.structure, b.pos);
    memcpy(b.bytes + no, b.strings, b.names);
    return total;
}
static void boot_context_cases(void)
{
    struct memory_map map = {.ram = {{0x1000, 0x8000}, {0x10000, 0x1000}}, .ram_count = 2};
    struct platform_boot boot = {
        .profile = "test",
        .firmware = "fdt",
        .console_bus = "mmio",
        .media = "test",
        .table_kind = "fdt",
        .memory = &map,
        .table = {0x3000, 0x1000}};
    assert(platform_boot_arena(&boot, (struct memory_range){0x4000, 0x2000}));
    assert(!platform_boot_arena(&boot, (struct memory_range){0x2000, 0x2000}));
    assert(!platform_boot_arena(&boot, (struct memory_range){0x8000, 0x2000}));
    assert(memory_reserve(&map, 0x5000, 0x1000, "fixture"));
    assert(!platform_boot_arena(&boot, (struct memory_range){0x4000, 0x2000}));
    map.ram[1].base = 0x8000;
    assert(!platform_boot_valid(&boot));
    map.ram[1].base = 0x10000;
    boot.table = (struct memory_range){UINT64_MAX - 15, 16};
    assert(!platform_boot_valid(&boot));
    puts("PASS: normalized boot context rejects overlapping RAM, out-of-range arenas and overflowing tables.");
}

static void parser_cases(void)
{
    struct memory_map m;
    size_t n;
    start(2, 2);
    memory(2, 2, 0, 0x1000000);
    memory(2, 2, 0x100000000ULL, 0x2000000);
    b.reservations[b.reserved++] = (struct memory_range){0x3001, 1};
    reserved_start(2, 2);
    begin("firmware@10000");
    reg("reg", 2, 2, 0x10000, 0x1000);
    property("no-map", NULL, 0);
    end();
    begin("disabled@20000");
    string("status", "disabled");
    reg("reg", 2, 2, 0x20000, 0x1000);
    end();
    end();
    begin("chosen");
    u64("linux,initrd-start", 0x800000);
    u64("linux,initrd-end", 0x810000);
    end();
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m));
    assert(m.ram_count == 2 && m.ram_bytes == 0x3000000 && m.reserved_count == 3 && m.dtb_size == n);
    assert(m.ram[1].base == 0x100000000ULL);

    start(1, 1);
    memory(1, 1, 0x100000, 0x100000);
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m) && m.ram_bytes == 0x100000);
    start(2, 1);
    memory(2, 1, 0, 0x100000);
    memory(2, 1, 0x80000, 0x100000);
    n = finish();
    assert(!fdt_read_boot_memory(b.bytes, n, &m));
    assert(fdt_read_memory(b.bytes, n, &m) && m.ram_count == 1 && m.ram_bytes == 0x180000);
    start(2, 2);
    begin("memory@0");
    string("device_type", "memory");
    unsigned char multiple[32] = {0};
    put32(multiple + 12, 0x10000);
    put32(multiple + 16, 1);
    put32(multiple + 28, 0x20000);
    property("reg", multiple, sizeof(multiple));
    end();
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m) && m.ram_count == 2 && m.ram_bytes == 0x30000);
    start(1, 1);
    memory(1, 1, 0, 0x100000);
    begin("memory@200000");
    string("status", "disabled");
    string("device_type", "memory");
    reg("reg", 1, 1, 0x200000, 0x100000);
    end();
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m) && m.ram_bytes == 0x100000);

    start(2, 2);
    memory(2, 2, 0, 0x1000000);
    reserved_start(2, 2);
    begin("cma");
    u32("size", 0x1000);
    reg("alloc-ranges", 2, 2, 0x400000, 0x200000);
    end();
    end();
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m) && m.reserved_count == 1 && m.reserved[0].range.size == 0x200000);
    start(2, 2);
    memory(2, 2, 0, 0x1000000);
    reserved_start(2, 2);
    begin("cma");
    u32("size", 0x1000);
    end();
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    memory(2, 2, 0, 0x1000000);
    reserved_start(2, 2);
    begin("cma");
    u32("size", 0x1000);
    reg("alloc-ranges", 2, 2, 0, 0);
    end();
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    memory(2, 2, UINT64_MAX - 4095, 8192);
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(1, 1);
    memory(1, 1, 0, 0x100000);
    begin("chosen");
    u32("linux,initrd-start", 0x80000);
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(1, 1);
    memory(1, 1, 0, 0x100000);
    begin("chosen");
    u32("linux,usable-memory-range", 1);
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    begin("memory@0");
    string("device_type", "memory");
    reg("reg", 2, 2, 0, 0x100000);
    reg("linux,usable-memory", 2, 2, 0, 0x80000);
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    memory(2, 2, 0, 0x100000);
    begin("reserved-memory");
    u32("#address-cells", 2);
    u32("#size-cells", 2);
    u32("ranges", 1);
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    memory(2, 2, 0, 0x100000);
    reserved_start(2, 2);
    begin("parent");
    begin("nested");
    reg("reg", 2, 2, 0x4000, 0x1000);
    end();
    end();
    end();
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    for (unsigned i = 0; i < MEMORY_MAX_RAM + 1; ++i) { memory(2, 2, i * 0x10000, 0x1000); }
    n = finish();
    assert(!fdt_read_memory(b.bytes, n, &m));
    start(2, 2);
    memory(2, 2, 0, 16ULL * 1024 * 1024 * 1024);
    reserved_start(2, 2);
    begin("linux,cma");
    u32("size", 0x4000000);
    reg("alloc-ranges", 2, 2, 0, 0x40000000);
    end();
    end();
    n = finish();
    assert(fdt_read_memory(b.bytes, n, &m));
    assert(memory_reserve(&m, 0, 0x200000, "boot guard"));
    assert(memory_reserve(&m, 0x80000, 0x120000, "kernel"));
    assert(memory_reserve(&m, 0x200000, 0x14000, "DTB"));
    size_t bytes = memory_pmm_workspace_bytes(&m);
    void *large_workspace = malloc(bytes);
    assert(large_workspace && pages_init(&m, large_workspace, bytes));
    assert(pages_stats().managed_pages == 15ULL * 1024 * 1024 * 1024 / PAGE_SIZE);
    uint64_t first;
    assert(page_alloc(&first) && first >= 0x40000000 && first < 16ULL * 1024 * 1024 * 1024);
    assert(page_free(first));
    free(large_workspace);
    puts(
        "PASS: DT cells, multi-bank/high RAM, overlap normalization, fixed/dynamic reservations, initrd and fail-closed cases");
}
static void allocator_cases(void)
{
    struct memory_map m = {0};
    uint64_t p[8] = {0};
    m.ram_count = 2;
    m.ram[0] = (struct memory_range){0x1000, 8 * PAGE_SIZE};
    m.ram[1] = (struct memory_range){0x100000000ULL, 2 * PAGE_SIZE};
    assert(memory_reserve(&m, 0x2001, 1, "partial"));
    assert(memory_reserve(&m, 0x3000, 0x2000, "first"));
    assert(memory_reserve(&m, 0x4000, 0x2000, "overlap"));
    assert(memory_normalize(&m));
    assert(INIT(&m));
    assert(pages_stats().managed_pages == 6 && pages_stats().free_pages == 6);
    struct page_audit audit;
    assert(pages_audit(&audit) && audit.buddy_free_pages == 6 && audit.bitmap_free_pages == 6);
    struct page_audit before = audit;
    workspace[0] |= UINT64_C(1) << 6; /* A managed free page is marked allocated. */
    assert(!pages_audit(&audit) && !memcmp(&audit, &before, sizeof(audit)));
    workspace[0] &= ~(UINT64_C(1) << 6);
    uint64_t saved_link = workspace[PMM_BITMAP_BYTES / 8];
    workspace[PMM_BITMAP_BYTES / 8] |= UINT64_C(0xffffffff) << 32;
    assert(!pages_audit(&audit) && !memcmp(&audit, &before, sizeof(audit)));
    workspace[PMM_BITMAP_BYTES / 8] = saved_link;
    assert(pages_audit(&audit));
    assert(!page_alloc(NULL));
    for (unsigned i = 0; i < 6; ++i) {
        assert(page_alloc(&p[i]));
        assert(!(p[i] & (PAGE_SIZE - 1)));
        assert(p[i] < 0x2000 || p[i] >= 0x6000);
        for (unsigned j = 0; j < i; ++j) { assert(p[i] != p[j]); }
    }
    unsigned high = 0;
    for (unsigned i = 0; i < 6; ++i) {
        if (p[i] >= 0x100000000ULL) { ++high; }
    }
    assert(high == 2 && !page_alloc(&p[6]));
    assert(pages_audit(&audit) && !audit.buddy_free_pages && !audit.bitmap_free_pages);
    assert(pages_stats().peak_allocated_pages == 6 && pages_stats().exhausted_allocations == 1);

    assert(!page_free(0x2000));
    assert(!page_free(0x9000));
    assert(!page_free(p[0] + 1));
    assert(!page_free(PMM_ADDRESS_LIMIT));
    assert(page_free(p[2]));
    assert(!page_free(p[2]));
    uint64_t replacement;
    assert(page_alloc(&replacement) && replacement == p[2]);
    for (unsigned i = 0; i < 6; ++i) { assert(page_free(p[i])); }
    assert(pages_stats().free_pages == 6 && pages_stats().allocated_pages == 0);
    assert(pages_stats().peak_allocated_pages == 6 && pages_stats().exhausted_allocations == 1);
    assert(!page_alloc_run(4, &replacement) && replacement == p[2]);
    assert(page_alloc_run(3, &replacement) && replacement == 0x6000);
    assert(page_alloc_run(2, &replacement) && replacement == 0x100000000ULL);
    assert(pages_stats().allocated_pages == 5);
    assert(page_free_run(0x6000, 3) && page_free_run(replacement, 2));
    assert(pages_audit(&audit) && audit.buddy_free_pages == 6);

    memset(&m, 0, sizeof(m));
    m.ram_count = 1;
    m.ram[0] = (struct memory_range){PMM_ADDRESS_LIMIT - PAGE_SIZE, 2 * PAGE_SIZE};
    assert(memory_normalize(&m) && INIT(&m));
    assert(
        pages_stats().managed_pages == 1 && !pages_stats().peak_allocated_pages &&
        !pages_stats().exhausted_allocations);
    assert(page_alloc(&replacement) && replacement == PMM_ADDRESS_LIMIT - PAGE_SIZE);
    assert(!page_alloc(&replacement));
    m.ram[0] = (struct memory_range){PMM_ADDRESS_LIMIT, 2 * PAGE_SIZE};
    assert(!INIT(&m));
    assert(!page_alloc(&replacement) && !page_free(p[0]));
    m.ram[0] = (struct memory_range){1, PAGE_SIZE - 1};
    assert(!INIT(&m));
    m.ram[0] = (struct memory_range){0x1000, PAGE_SIZE};
    assert(memory_reserve(&m, 0x1000, PAGE_SIZE, "all"));
    assert(!INIT(&m));
    assert(!memory_reserve(&m, UINT64_MAX, 1, "overflow"));
    puts(
        "PASS: page uniqueness, holes, overlapping/partial reservations, high addresses, exhaustion, reuse, double-free and cap");
}
static void workspace_cases(void)
{
    struct memory_map m = {0};
    m.ram_count = 1;
    m.ram[0] = (struct memory_range){0x40000000, 4 * PMM_BITMAP_BYTES};
    assert(memory_normalize(&m));
    assert(memory_reserve(&m, 0x40000000, 0x20001, "unaligned guard"));
    assert(memory_reserve(&m, 0x40010000, 0x30000, "overlap"));
    size_t bytes = memory_pmm_workspace_bytes(&m);
    assert(bytes == PMM_BITMAP_BYTES + 4 * PMM_BITMAP_BYTES / PAGE_SIZE * PMM_FRAME_BYTES);
    uint64_t address = 0xdeadbeef;
    assert(memory_claim_pmm(&m, &address) && address == 0x40040000 && m.reserved_count == 3);
    assert(!strcmp(m.reserved[2].reason, "physical page allocator") && m.reserved[2].range.size == bytes);
    assert(INIT(&m) && !page_free(address));
    uint64_t p;
    unsigned count = 0;
    while (page_alloc(&p)) {
        assert(p < address || p >= address + bytes);
        ++count;
    }
    assert(count == (4 * PMM_BITMAP_BYTES - 0x40000 - bytes) / PAGE_SIZE);
    struct memory_map bad = m;
    bad.ram[0].size = PMM_BITMAP_BYTES - 1;
    address = 0xdeadbeef;
    unsigned reservations = bad.reserved_count;
    assert(!memory_claim_pmm(&bad, &address) && address == 0xdeadbeef && bad.reserved_count == reservations);
    bad = m;
    bad.reserved_count = MEMORY_MAX_RESERVED;
    assert(!memory_claim_pmm(&bad, &address));
    bad = m;
    bad.ram[0] = (struct memory_range){PMM_ADDRESS_LIMIT, 2 * PMM_BITMAP_BYTES};
    assert(!memory_claim_pmm(&bad, &address));
    bad = m;
    bad.reserved[0].range = (struct memory_range){UINT64_MAX, 2};
    assert(!memory_claim_pmm(&bad, &address));
    bad = m;
    bad.ram_count = 2;
    bad.ram[1] = bad.ram[0];
    assert(!memory_claim_pmm(&bad, &address));
    memset(workspace, 0xa5, sizeof(workspace));
    assert(!pages_init(&m, workspace, bytes - 1) && workspace[0] == 0xa5a5a5a5a5a5a5a5ULL);
    assert(!pages_init(&m, (unsigned char *)workspace + 1, sizeof(workspace)) && !page_alloc(&p));
    assert(!pages_init(&m, NULL, PMM_BITMAP_BYTES));
    puts("PASS: RAM-sized allocator workspace, overlap/alignment/cap/exhaustion checks and self-reservation.");
}
static void cache_pool_cases(void)
{
    struct memory_map map = {.ram = {{0x40000000, 8 * PMM_BITMAP_BYTES}}, .ram_count = 1};
    assert(memory_normalize(&map));
    uint64_t bitmap;
    assert(memory_claim_pmm(&map, &bitmap));
    assert(memory_reserve(&map, 0x40200000, 4097, "firmware reservation"));
    assert(memory_claim_cache_pools(&map) && memory_claim_user_pool(&map) && INIT(&map));
    struct memory_range dma = page_pool_range(PAGE_POOL_DMA), heap = page_pool_range(PAGE_POOL_HEAP);
    assert(dma.size == PAGE_POOL_PAGES * PAGE_SIZE && heap.size == dma.size && dma.base + dma.size <= heap.base);
    assert(
        dma.base % (PAGE_POOL_ALIGNMENT_PAGES * PAGE_SIZE) == 0 &&
        heap.base % (PAGE_POOL_ALIGNMENT_PAGES * PAGE_SIZE) == 0);
    assert(page_window_layout(dma).managed == 0 && page_window_layout(heap).managed == 0 && !page_free(bitmap));

    struct memory_range user = page_pool_range(PAGE_POOL_USER);
    assert(user.size == PAGE_POOL_USER_PAGES * PAGE_SIZE && user.base >= heap.base + heap.size);
    assert(page_window_layout(user).managed == 0);
    uint64_t physical = UINT64_MAX;
    assert(!page_alloc_window(1, 1, 0, dma, &physical) && physical == UINT64_MAX);
    assert(!page_pool_alloc(PAGE_POOL_DMA, 1, heap, &physical) && physical == UINT64_MAX);
    assert(!page_pool_alloc(PAGE_POOL_DMA, 1, user, &physical) && physical == UINT64_MAX);
    assert(page_pool_alloc(PAGE_POOL_USER, PAGE_POOL_USER_PAGES, user, &physical) && physical == user.base);
    assert(!page_pool_alloc(PAGE_POOL_USER, 1, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical));
    assert(
        page_free_run(user.base, PAGE_POOL_USER_PAGES) &&
        page_pool_layout(PAGE_POOL_USER).free == PAGE_POOL_USER_PAGES);
    struct memory_range window = {dma.base + PAGE_SIZE, 26 * PAGE_SIZE};
    assert(page_pool_alloc(PAGE_POOL_DMA, 26, window, &physical) && physical == window.base);
    assert(page_pool_layout(PAGE_POOL_DMA).free == PAGE_POOL_PAGES - 26);
    assert(page_pool_alloc(PAGE_POOL_HEAP, PAGE_POOL_PAGES, heap, &physical) && physical == heap.base);
    assert(!page_pool_alloc(PAGE_POOL_HEAP, 1, heap, &physical));
    assert(!page_free_run(heap.base - PAGE_SIZE, 2));
    assert(page_free_run(heap.base, PAGE_POOL_PAGES) && page_free_run(window.base, 26));
    assert(pages_stats().allocated_pages == 0 && page_pool_layout(PAGE_POOL_DMA).free == PAGE_POOL_PAGES);

    uint64_t general = pages_stats().free_pages - 2 * PAGE_POOL_PAGES - PAGE_POOL_USER_PAGES;
    for (uint64_t i = 0; i < general; ++i) {
        assert(page_alloc(&physical));
        assert(
            (physical < dma.base || physical >= dma.base + dma.size) &&
            (physical < heap.base || physical >= heap.base + heap.size) &&
            (physical < user.base || physical >= user.base + user.size));
    }
    assert(!page_alloc(&physical) && page_pool_layout(PAGE_POOL_HEAP).free == PAGE_POOL_PAGES);
    struct memory_map bad = map;
    assert(memory_reserve(&bad, heap.base + PAGE_SIZE, PAGE_SIZE, "conflicting reservation") && !INIT(&bad));
    bad = map;
    bad.pools[PAGE_POOL_HEAP] = bad.pools[PAGE_POOL_DMA];
    assert(!INIT(&bad));
    struct memory_map small = {.ram = {{0x40000000, PAGE_POOL_PAGES * PAGE_SIZE}}, .ram_count = 1};
    assert(!memory_claim_cache_pools(&small) && !small.reserved_count && !small.pools[PAGE_POOL_DMA].size);
    puts("PASS: DMA, heap and EL0 pools stay isolated from ordinary pages and restore combined accounting.");
}
static void run_cases(void)
{
    struct memory_map m = {0};
    m.ram_count = 1;
    m.ram[0] = (struct memory_range){0x1000, 0x18000};
    assert(memory_reserve(&m, 0x6000, 0x3000, "hole") && INIT(&m));
    uint64_t aligned = 0, small = 0, unchanged = 0xdeadbeef;
    assert(!page_alloc_aligned(1, 0, &unchanged) && !page_alloc_aligned(1, 3, &unchanged));
    assert(!page_alloc_aligned(0, 4, &unchanged) && !page_alloc_aligned(1, 1u << 31, &unchanged));
    assert(unchanged == 0xdeadbeef && pages_stats().allocated_pages == 0);
    assert(page_alloc_aligned(3, 4, &aligned) && aligned == 0xc000);
    assert(page_alloc_window(2, 2, 0, (struct memory_range){0x2000, 2 * PAGE_SIZE}, &small) && small == 0x2000);
    assert(!page_free_run(small, 3) && !page_free_run(0x5000, 5));
    assert(!page_free_run(small, 0) && !page_free_run(small + 1, 2) && !page_free_run(small, UINT32_MAX));
    assert(pages_stats().allocated_pages == 5);
    assert(page_free_run(small, 2) && !page_free_run(small, 2));
    assert(page_free_run(aligned, 3) && pages_stats().allocated_pages == 0);
    assert(page_alloc_aligned(3, 4, &small) && small == aligned && page_free_run(small, 3));

    m.reserved_count = 0;
    m.ram[0] = (struct memory_range){0x3d000, 0x9000};
    assert(INIT(&m));
    assert(page_alloc_run(6, &small) && small == 0x3d000);
    assert(!page_free_run(small, 7) && pages_stats().allocated_pages == 6);
    assert(page_free_run(small, 6) && pages_stats().allocated_pages == 0);
    assert(page_alloc_aligned(3, 4, &aligned) && aligned == 0x40000 && page_free_run(aligned, 3));
    puts("PASS: aligned runs skip holes and occupied pages; whole-run release is atomic across bitmap words.");
}
struct compact_fixture {
    uint64_t first, second;
    unsigned moves;
};
static bool compact_movable(void *context, uint64_t physical)
{
    const struct compact_fixture *fixture = context;
    return physical == fixture->first || physical == fixture->second;
}
static void compact_relocate(void *context, uint64_t source, uint64_t destination)
{
    struct compact_fixture *fixture = context;
    if (fixture->first == source) {
        fixture->first = destination;
    } else {
        assert(fixture->second == source);
        fixture->second = destination;
    }
    ++fixture->moves;
}
static void compaction_cases(void)
{
    const uint64_t base = 0x1000, end = base + 4 * PAGE_SIZE;
    struct memory_map map = {.ram = {{base, 6 * PAGE_SIZE}}, .ram_count = 1};
    const struct page_move_ops ops = {compact_movable, compact_relocate};
    unsigned moved = 99;
    uint64_t span;
    assert(INIT(&map) && page_alloc_run(6, &span) && span == base);
    assert(page_free(base + PAGE_SIZE) && page_free(base + 3 * PAGE_SIZE) && page_free(end));
    struct compact_fixture parts = {base, base + 2 * PAGE_SIZE, 0};
    assert(!page_alloc_window(4, 1, 0, (struct memory_range){base, 4 * PAGE_SIZE}, &span));
    assert(!page_compact_run(base, 4, &ops, &parts, &moved));
    assert(moved == 99 && !parts.moves && pages_stats().free_pages == 3);
    assert(!page_compact_run(base, 6, &ops, &parts, &moved));
    assert(!parts.moves);
    assert(page_free(end + PAGE_SIZE));
    struct compact_fixture pinned = parts;
    pinned.second = 0;
    assert(!page_compact_run(base, 4, &ops, &pinned, &moved) && !pinned.moves);
    assert(page_compact_run(base, 4, &ops, &parts, &moved) && moved == 2 && parts.moves == 2);
    assert(parts.first >= end && parts.second >= end && parts.first != parts.second);
    assert(page_free(parts.first) && page_free(parts.second) && page_free_run(base, 4));
    assert(pages_stats().free_pages == 6 && pages_stats().allocated_pages == 0);
    puts("PASS: compaction handles fragmentation, rejects pinned pages and rolls back partial reservations.");
}
static void window_cases(void)
{
    struct memory_map map = {0};
    map.ram_count = 2;
    map.ram[0] = (struct memory_range){5 * PAGE_SIZE, 18 * PAGE_SIZE};
    map.ram[1] = (struct memory_range){1ULL << 32, 8 * PAGE_SIZE};
    assert(memory_reserve(&map, 12 * PAGE_SIZE, PAGE_SIZE, "hole") && INIT(&map));
    struct page_zone_info zone;
    assert(
        page_zone_info(PAGE_ZONE_DMA32, &zone) && zone.ram_pages == 18 && zone.reserved_pages == 1 &&
        zone.managed_pages == 17 && zone.free_pages == 17);
    assert(
        page_zone_info(PAGE_ZONE_HIGH, &zone) && zone.ram_pages == 8 && zone.reserved_pages == 0 &&
        zone.free_pages == 8);
    uint64_t high_page;
    assert(page_zone_alloc(PAGE_ZONE_HIGH, 8, 8, &high_page) && high_page == (UINT64_C(1) << 32));
    assert(page_zone_info(PAGE_ZONE_HIGH, &zone) && !zone.free_pages);
    assert(!page_zone_alloc(PAGE_ZONE_HIGH, 1, 1, &high_page));
    assert(page_free_run(high_page, 8));
    const struct memory_range low = {5 * PAGE_SIZE + 1, 16 * PAGE_SIZE};
    struct page_layout layout = page_window_layout(low);
    assert(layout.managed == 14 && layout.free == 14 && layout.runs == 2 && layout.largest == 8);
    uint64_t base = 0;
    assert(page_alloc_window(3, 2, 4, low, &base) && base == 8 * PAGE_SIZE);
    layout = page_window_layout(low);
    assert(layout.free == 11 && layout.runs == 3 && layout.largest == 8);
    assert(page_free_run(base, 3));
    struct memory_range high = {1ULL << 32, UINT64_MAX};
    assert(page_alloc_window(8, 8, 8, high, &base) && base == high.base);
    assert(!page_alloc_window(1, 1, 1, high, &base) && base == high.base);
    assert(!page_alloc_window(2, 1, 1, low, &base) && !page_alloc_window(1, 1, 3, low, &base));
    assert(!page_alloc_window(1, 1, 0, (struct memory_range){PAGE_SIZE, 2}, &base));
    assert(page_free_run(base, 8) && pages_stats().allocated_pages == 0);
    puts("PASS: address windows, partial pages, boundaries, alignment, zone fragmentation and full release.");
}
static void buddy_cases(void)
{
    const uint64_t base = 0x40000000;
    enum { BLOCK_PAGES = 1u << PMM_BUDDY_MAX_ORDER };
    struct memory_map map = {.ram = {{base, 2 * BLOCK_PAGES * PAGE_SIZE}}, .ram_count = 1};
    assert(INIT(&map));
    uint64_t boundary = base + (BLOCK_PAGES - 1) * PAGE_SIZE, physical;
    assert(
        page_alloc_window(33, 1, 0, (struct memory_range){boundary, 33 * PAGE_SIZE}, &physical) &&
        physical == boundary);
    assert(page_free_run(boundary, 33));
    assert(page_alloc_run(BLOCK_PAGES + 1, &physical) && physical == base);
    assert(page_free_run(physical, BLOCK_PAGES + 1));
    for (unsigned order = 0; order <= PMM_BUDDY_MAX_ORDER; ++order) {
        unsigned count = 1u << order;
        assert(page_alloc_aligned(count, count, &physical) && !(physical % (count * PAGE_SIZE)));
        assert(page_free_run(physical, count));
    }
    static uint64_t singles[2 * BLOCK_PAGES];
    for (unsigned i = 0; i < 2 * BLOCK_PAGES; ++i) { assert(page_alloc(&singles[i])); }
    assert(!page_alloc(&physical));
    for (unsigned i = 0; i < 2 * BLOCK_PAGES; ++i) {
        if (!((singles[i] / PAGE_SIZE) & 1)) { assert(page_free(singles[i])); }
    }
    struct page_layout layout = page_window_layout(map.ram[0]);
    assert(layout.free == BLOCK_PAGES && layout.largest == 1 && !page_alloc_aligned(2, 2, &physical));
    for (unsigned i = 0; i < 2 * BLOCK_PAGES; ++i) {
        if ((singles[i] / PAGE_SIZE) & 1) { assert(page_free(singles[i])); }
    }
    uint64_t other;
    assert(page_alloc_aligned(BLOCK_PAGES, BLOCK_PAGES, &physical));
    assert(page_alloc_aligned(BLOCK_PAGES, BLOCK_PAGES, &other) && physical != other);
    assert(page_free_run(physical, BLOCK_PAGES) && page_free_run(other, BLOCK_PAGES));
    assert(pages_stats().free_pages == 2 * BLOCK_PAGES && !pages_stats().allocated_pages);
    puts("PASS: all buddy orders, split and coalesce, checkerboard fragmentation and exact cross-block runs.");
}

enum { BENCH_PAGES = 8192, BENCH_SLOTS = 1024, BENCH_OPERATIONS = 65536 };
static uint64_t reference_bitmap[BENCH_PAGES / 64];
static unsigned reference_hint;
static const uint64_t bench_base = 0x40000000;
static void reference_change(unsigned first, unsigned count, bool allocate)
{
    for (unsigned page = first; page < first + count; ++page) {
        uint64_t bit = 1ULL << (page % 64);
        if (allocate) {
            reference_bitmap[page / 64] |= bit;
        } else {
            reference_bitmap[page / 64] &= ~bit;
        }
    }
}

/* The old next-word singleton and aligned first-fit bitmap searches. Both
 * allocators replay the same requests against the same contiguous arena. */
static bool reference_allocate(unsigned count, uint64_t *physical)
{
    if (count == 1) {
        unsigned word = reference_hint;
        do {
            if (reference_bitmap[word] != UINT64_MAX) {
                unsigned bit = (unsigned)__builtin_ctzll(~reference_bitmap[word]);
                reference_bitmap[word] |= 1ULL << bit;
                reference_hint = word;
                *physical = bench_base + (word * 64 + bit) * PAGE_SIZE;
                return true;
            }
            word = (word + 1) % (BENCH_PAGES / 64);
        } while (word != reference_hint);
        return false;
    }
    for (unsigned first = 0; first <= BENCH_PAGES - count;) {
        if (reference_bitmap[first / 64] == UINT64_MAX) {
            first = (first / 64 + 1) * 64;
            continue;
        }
        unsigned page = first;
        while (page < first + count && !(reference_bitmap[page / 64] & (1ULL << (page % 64)))) { ++page; }
        if (page == first + count) {
            reference_change(first, count, true);
            *physical = bench_base + first * PAGE_SIZE;
            return true;
        }
        first = (page + count) & ~(count - 1);
    }
    return false;
}

static void reference_release(uint64_t physical, unsigned count)
{
    unsigned first = (unsigned)((physical - bench_base) / PAGE_SIZE);
    reference_change(first, count, false);
    if (first / 64 < reference_hint) { reference_hint = first / 64; }
}

static struct page_layout reference_layout(void)
{
    struct page_layout layout = {.managed = BENCH_PAGES};
    unsigned run = 0;
    for (unsigned i = 0; i < BENCH_PAGES; ++i) {
        if (reference_bitmap[i / 64] & (1ULL << (i % 64))) {
            run = 0;
            continue;
        }
        if (!run++) { ++layout.runs; }
        ++layout.free;
        if (run > layout.largest) { layout.largest = run; }
    }
    return layout;
}

static void allocator_benchmark(void)
{
    static struct {
        uint64_t physical;
        unsigned count;
    } slots[BENCH_SLOTS];
    struct memory_map map = {.ram = {{bench_base, BENCH_PAGES * PAGE_SIZE}}, .ram_count = 1};
    LARGE_INTEGER hz;
    assert(QueryPerformanceFrequency(&hz));
    for (unsigned buddy = 0; buddy < 2; ++buddy) {
        assert(INIT(&map));
        memset(slots, 0, sizeof(slots));
        unsigned random = 0x91d04171, failures = 0, allocated = 0;
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        for (unsigned i = 0; i < BENCH_OPERATIONS; ++i) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            unsigned slot = random % BENCH_SLOTS, count = slots[slot].count;
            if (count) {
                if (buddy) {
                    assert(page_free_run(slots[slot].physical, count));
                } else {
                    reference_release(slots[slot].physical, count);
                }
                allocated -= count;
                slots[slot].count = 0;
            } else {
                count = 1u << ((random >> 16) % 7);
                uint64_t physical = UINT64_MAX;
                bool ok = buddy ? (count == 1 ? page_alloc(&physical) : page_alloc_aligned(count, count, &physical))
                                : reference_allocate(count, &physical);
                if (ok) {
                    slots[slot].physical = physical;
                    slots[slot].count = count;
                    allocated += count;
                } else {
                    assert(physical == UINT64_MAX);
                    ++failures;
                }
            }
        }
        QueryPerformanceCounter(&end);
        struct page_layout layout = buddy ? page_window_layout(map.ram[0]) : reference_layout();
        assert(allocated + layout.free == BENCH_PAGES);
        if (buddy) {
            struct page_audit audit;
            assert(pages_audit(&audit) && audit.buddy_free_pages == layout.free);
        }
        printf(
            "%s: %u requests, %.1f ns/request, failures=%u free=%llu runs=%llu largest=%llu pages\n",
            buddy ? "Buddy" : "Bitmap reference", BENCH_OPERATIONS,
            (end.QuadPart - start.QuadPart) * 1e9 / (hz.QuadPart * BENCH_OPERATIONS), failures,
            (unsigned long long)layout.free, (unsigned long long)layout.runs, (unsigned long long)layout.largest);
        for (unsigned slot = 0; slot < BENCH_SLOTS; ++slot) {
            if (!slots[slot].count) { continue; }
            if (buddy) {
                assert(page_free_run(slots[slot].physical, slots[slot].count));
            } else {
                reference_release(slots[slot].physical, slots[slot].count);
            }
        }
        layout = buddy ? page_window_layout(map.ram[0]) : reference_layout();
        assert(layout.free == BENCH_PAGES && layout.largest == BENCH_PAGES && layout.runs == 1);
        if (buddy) {
            struct page_audit audit;
            assert(pages_audit(&audit) && audit.buddy_free_pages == BENCH_PAGES);
        }
    }
    puts("PASS: buddy and bitmap fragmentation benchmark released every live run.");
}
static void guarded_cases(void)
{
    start(2, 2);
    memory(2, 2, 0, 0x1000000);
    size_t n = finish();
    SYSTEM_INFO sys;
    GetSystemInfo(&sys);
    size_t rounded = (n + sys.dwPageSize - 1) / sys.dwPageSize * sys.dwPageSize;
    unsigned char *allocation = VirtualAlloc(NULL, rounded + sys.dwPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(allocation);
    DWORD old;
    assert(VirtualProtect(allocation + rounded, sys.dwPageSize, PAGE_NOACCESS, &old));
    unsigned char *guarded = allocation + rounded - n;
    memcpy(guarded, b.bytes, n);
    struct memory_map result, sentinel;
    memset(&sentinel, 0xa5, sizeof(sentinel));
    for (size_t length = 0; length < n; ++length) {
        memcpy(guarded + n - length, b.bytes, length);
        result = sentinel;
        assert(!fdt_read_memory(guarded + n - length, length, &result));
        assert(!memcmp(&result, &sentinel, sizeof(result)));
    }
    uint32_t random = 0x91d04171;
    for (unsigned i = 0; i < 5000; ++i) {
        memcpy(guarded, b.bytes, n);
        random = random * 1664525u + 1013904223u;
        guarded[random % n] ^= (unsigned char)(1u << (i % 8));
        result = sentinel;
        if (!fdt_read_memory(guarded, n, &result)) {
            assert(!memcmp(&result, &sentinel, sizeof(result)));
        } else {
            assert(result.ram_count > 0 && result.ram_count <= MEMORY_MAX_RAM);
        }
    }
    assert(!fdt_read_memory(NULL, n, &result));
    assert(!fdt_read_memory(b.bytes, n, NULL));
    VirtualFree(allocation, 0, MEM_RELEASE);
    puts("PASS: every input truncation and 5000 guard-page mutations; failures preserve output");
}
static void real_dtb(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    assert(!fseek(f, 0, SEEK_END));
    long n = ftell(f);
    assert(n >= 40 && n <= 0x200000);
    rewind(f);
    unsigned char *data = malloc((size_t)n);
    assert(data);
    assert(fread(data, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    struct memory_map map;
    assert(fdt_read_memory(data, (size_t)n, &map));
    printf(
        "PASS: reference DTB %s: RAM banks=%u reservations=%u bytes=%llu (template, not hardware capacity)\n", path,
        map.ram_count, map.reserved_count, (unsigned long long)map.ram_bytes);
    free(data);
}
int main(int argc, char **argv)
{
    memory_helpers();
    boot_context_cases();
    parser_cases();
    allocator_cases();
    workspace_cases();
    cache_pool_cases();
    run_cases();
    window_cases();
    guarded_cases();
    buddy_cases();
    compaction_cases();
    allocator_benchmark();
    for (int i = 1; i < argc; ++i) { real_dtb(argv[i]); }
    return 0;
}
