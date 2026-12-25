#include "console.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "process.h"
#include "smp_lock.h"
#include <string.h>

enum { SLOT_COUNT = 16, MAX_RUN_PAGES = 256 };
struct page_slot {
    uint64_t physical;
    unsigned count;
};
static struct page_slot slots[SLOT_COUNT];

static bool word(const char **cursor, const char *name)
{
    const char *p = *cursor;
    while (*name && *p == *name) {
        ++p;
        ++name;
    }
    if (*name || (*p && *p != ' ')) { return false; }
    while (*p == ' ') { ++p; }
    *cursor = p;
    return true;
}

static bool number(const char **cursor, unsigned *out)
{
    const char *p = *cursor;
    if (*p < '0' || *p > '9') { return false; }
    unsigned n = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p - '0');
        if (n > (UINT32_MAX - digit) / 10) { return false; }
        n = n * 10 + digit;
        ++p;
    }
    if (*p && *p != ' ') { return false; }
    while (*p == ' ') { ++p; }
    *cursor = p;
    *out = n;
    return true;
}

static bool zone(const char **p, struct memory_range *range)
{
    const uint64_t split = 1ULL << 32;
    if (word(p, "low32")) {
        *range = (struct memory_range){0, split};
    } else if (word(p, "high")) {
        *range = (struct memory_range){split, PMM_ADDRESS_LIMIT - split};
    } else if (word(p, "all")) {
        *range = (struct memory_range){0, PMM_ADDRESS_LIMIT};
    } else {
        return false;
    }
    return !**p;
}

static void inventory(unsigned i)
{
    console_write("slot=");
    console_u64(i);
    console_write(" physical=");
    console_hex(slots[i].physical);
    console_write(" bytes=");
    console_u64(slots[i].count * PAGE_SIZE);
    console_write("\n");
}

static void allocate(const char *args, bool single)
{
    unsigned pages = 1, alignment = 1, boundary = 0;
    struct memory_range range = {0, PMM_ADDRESS_LIMIT};
    if ((single && *args) ||
        (!single &&
         (!number(&args, &pages) || !pages || pages > MAX_RUN_PAGES || !number(&args, &alignment) || !alignment ||
          (alignment & (alignment - 1)) || !number(&args, &boundary) ||
          (boundary && ((boundary & (boundary - 1)) || pages > boundary)) || !zone(&args, &range)))) {
        console_write("Usage: pagealloc or pagerun <1..256> <alignment-pages> <boundary-pages|0> <all|low32|high>\n");
        return;
    }
    unsigned i = 0;
    while (i < SLOT_COUNT && slots[i].count) { ++i; }
    if (i == SLOT_COUNT) {
        console_write("Monitor page slots full; use pagefree <slot>.\n");
        return;
    }
    bool ok = single ? page_alloc(&slots[i].physical)
                     : page_alloc_window(pages, alignment, boundary, range, &slots[i].physical);
    if (!ok) {
        console_write("No suitable physical page run.\n");
        return;
    }
    slots[i].count = pages;
    console_write("Allocated ");
    inventory(i);
}
static void compact(const char *args)
{
    uint64_t base = 0;
    unsigned pages;
    if (args[0] == '0' && args[1] == 'x') {
        args += 2;
        while (base < PMM_ADDRESS_LIMIT) {
            unsigned digit = (unsigned)(unsigned char)*args;
            if (digit >= '0' && digit <= '9') {
                digit -= '0';
            } else if ((digit | 32) >= 'a' && (digit | 32) <= 'f') {
                digit = (digit | 32) - 'a' + 10;
            } else {
                break;
            }
            base = (base << 4) | digit;
            ++args;
        }
    }
    bool separated = *args == ' ';
    while (*args == ' ') { ++args; }
    if (!base || base >= PMM_ADDRESS_LIMIT || !separated || !number(&args, &pages) || *args || !pages ||
        pages > PAGE_COMPACT_MAX) {
        console_write("Usage: compactrun <0x physical address> <1..64 pages>\n");
        return;
    }
    unsigned slot = 0, moved;
    while (slot < SLOT_COUNT && slots[slot].count) { ++slot; }
    if (slot == SLOT_COUNT) {
        console_write("Monitor page slots full; use pagefree <slot>.\n");
        return;
    }
    if (!process_compact_run(base, pages, &moved)) {
        console_write("Physical run unavailable after compaction.\n");
        return;
    }
    slots[slot] = (struct page_slot){base, pages};
    console_write("Compacted moved=");
    console_u64(moved);
    console_write(" ");
    inventory(slot);
}

static void release_pages(const char *args, bool trim)
{
    unsigned i, keep = 0;
    if (!number(&args, &i) || i >= SLOT_COUNT || !slots[i].count) {
        console_write("Invalid or unallocated page slot.\n");
        return;
    }
    if ((trim && (!number(&args, &keep) || !keep || keep >= slots[i].count)) || *args) {
        console_write("Expected a slot for pagefree, or slot and smaller positive page count for pagetrim.\n");
        return;
    }
    if (!page_free_run(slots[i].physical + keep * PAGE_SIZE, slots[i].count - keep)) {
        console_write("Page release rejected.\n");
        return;
    }
    slots[i].count = keep;
    if (keep) {
        console_write("Trimmed ");
        inventory(i);
    } else {
        console_write("Freed slot=");
        console_u64(i);
        console_write("\n");
    }
}

static void copy_bytes(volatile unsigned char *out, const unsigned char *in)
{
    for (size_t i = 0; i < PAGE_SIZE; ++i) { out[i] = in[i]; }
}

static void fill_bytes(volatile unsigned char *out, unsigned char value)
{
    for (size_t i = 0; i < PAGE_SIZE; ++i) { out[i] = value; }
}

static bool check_page(const unsigned char *page, const unsigned char *source, unsigned char fill)
{
    for (size_t i = 0; i < PAGE_SIZE; ++i) {
        if (page[i] != (source ? source[i] : fill)) { return false; }
    }
    return true;
}

static void benchmark(void)
{
    enum { REPEATS = 128 };
    uint64_t scratch;
    if (!page_alloc_run(2, &scratch)) {
        console_write("membench requires two contiguous scratch pages.\n");
        return;
    }
    unsigned char *source = (void *)(uintptr_t)scratch;
    unsigned char *target = source + PAGE_SIZE;
    for (size_t i = 0; i < PAGE_SIZE; ++i) { source[i] = (unsigned char)(i * 17 + i / 256); }
    memset(target, 0, PAGE_SIZE);

    uint64_t start = timer_ticks();
    for (unsigned i = 0; i < REPEATS; ++i) { copy_bytes(target, source); }
    uint64_t byte_copy = timer_ticks() - start;
    bool valid = check_page(target, source, 0);
    memset(target, 0, PAGE_SIZE);
    start = timer_ticks();
    for (unsigned i = 0; i < REPEATS; ++i) { memcpy(target, source, PAGE_SIZE); }
    uint64_t word_copy = timer_ticks() - start;
    valid &= check_page(target, source, 0);

    start = timer_ticks();
    for (unsigned i = 0; i < REPEATS; ++i) { fill_bytes(target, (unsigned char)i); }
    uint64_t byte_fill = timer_ticks() - start;
    valid &= check_page(target, NULL, REPEATS - 1);
    start = timer_ticks();
    for (unsigned i = 0; i < REPEATS; ++i) { memset(target, (int)i + 128, PAGE_SIZE); }
    uint64_t word_fill = timer_ticks() - start;
    valid &= check_page(target, NULL, 255);
    valid &= page_zero(scratch + PAGE_SIZE) == 0 && check_page(target, NULL, 0) &&
        source[PAGE_SIZE - 1] == (unsigned char)((PAGE_SIZE - 1) * 17 + (PAGE_SIZE - 1) / 256);
    bool released = page_free_run(scratch, 2);

    console_write("Memory benchmark bytes_per_case=");
    console_u64(REPEATS * PAGE_SIZE);
    console_write(" counter_hz=");
    console_u64(timer_frequency());
    console_write("\n");
    console_write("copy byte_ticks=");
    console_u64(byte_copy);
    console_write(" word_ticks=");
    console_u64(word_copy);
    console_write("\n");
    console_write("fill byte_ticks=");
    console_u64(byte_fill);
    console_write(" word_ticks=");
    console_u64(word_fill);
    console_write("\n");
    console_write(
        valid && released ? "PASS: memory copy and fill verified; scratch pages released.\n"
                          : "FAIL: memory benchmark data or page release.\n");
}

static bool cache_copy(uint64_t physical, uint64_t *ticks)
{
    unsigned char *source = (void *)(uintptr_t)physical, *target = source + PAGE_SIZE;
    for (size_t i = 0; i < PAGE_SIZE; ++i) { source[i] = (unsigned char)(i * 31 + i / 256); }
    memset(target, 0, PAGE_SIZE);
    uint64_t start = timer_ticks();
    for (unsigned i = 0; i < 128; ++i) { memcpy(target, source, PAGE_SIZE); }
    *ticks = timer_ticks() - start;
    return check_page(target, source, 0);
}

static void cache_benchmark(void)
{
    if (!mmu_writeback_active()) {
        console_write("cachebench requires the ouros.cache=wb boot profile.\n");
        return;
    }
    uint64_t nc, wb, nc_ticks, wb_ticks;
    if (!page_alloc_run(2, &nc)) {
        console_write("cachebench needs two ordinary pages.\n");
        return;
    }
    if (!page_pool_alloc(PAGE_POOL_HEAP, 3, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &wb)) {
        console_write(
            page_free_run(nc, 2) ? "cachebench needs two write-back pages.\n" : "FAIL: cachebench scratch release.\n");
        return;
    }
    bool ok = mmu_dma_buffer(nc, 2 * PAGE_SIZE) && !mmu_dma_buffer(wb, 3 * PAGE_SIZE);
    ok &= cache_copy(nc, &nc_ticks);
    ok &= cache_copy(wb, &wb_ticks);
    unsigned char *first = (void *)(uintptr_t)wb, *middle = first + PAGE_SIZE, *last = middle + PAGE_SIZE;
    memset(first, 0xb7, PAGE_SIZE);
    memset(last, 0x6e, PAGE_SIZE);
    unsigned zero_block = page_zero(wb + PAGE_SIZE);
    ok &= check_page(first, NULL, 0xb7) && check_page(middle, NULL, 0) && check_page(last, NULL, 0x6e);
    ok &= page_free_run(nc, 2);
    ok &= page_free_run(wb, 3);
    console_write("Cache benchmark copy_bytes=");
    console_u64(128 * PAGE_SIZE);
    console_write(" counter_hz=");
    console_u64(timer_frequency());
    console_write(" nc_ticks=");
    console_u64(nc_ticks);
    console_write(" wb_ticks=");
    console_u64(wb_ticks);
    console_write(" zero_block=");
    console_u64(zero_block);
    console_write("\n");
    console_write(
        ok ? "PASS: cache benchmark verified data, DMA exclusion and scratch release.\n"
           : "FAIL: cache benchmark data, mapping or scratch release.\n");
}

static void magazine_info(void)
{
    if (!pages_magazine_stats(SMP_LOCK_BOOT).enabled) {
        console_write("Page magazines inactive. The shared PMM is available.\n");
        return;
    }
    for (unsigned slot = 0; slot < SMP_LOCK_SLOTS; ++slot) {
        struct page_magazine_stats state = pages_magazine_stats(slot);
        console_write("PCP slot=");
        console_u64(slot);
        console_write(slot == SMP_LOCK_BOOT ? " role=boot" : " role=worker");
        console_write(" cached=");
        console_u64(state.cached);
        console_write(" alloc_hits=");
        console_u64(state.alloc_hits);
        console_write(" free_hits=");
        console_u64(state.free_hits);
        console_write(" refills=");
        console_u64(state.refills);
        console_write(" drained=");
        console_u64(state.drained);
        console_write("\n");
    }
}

static void magazine_test(void)
{
    struct page_magazine_stats before = pages_magazine_stats(SMP_LOCK_BOOT);
    if (!before.enabled) {
        console_write("Page magazine test requires smpstart and the write-back EL0 profile.\n");
        return;
    }
    uint64_t page, again;
    struct page_stats baseline = pages_stats();
    if (!page_alloc(&page)) {
        console_write("FAIL: page magazine test allocation.\n");
        return;
    }
    bool returned = page_free(page);
    bool rejected = returned && !page_references(page) && !page_free(page);
    bool reclaimed = returned && page_alloc_window(1, 1, 0, (struct memory_range){page, PAGE_SIZE}, &again);
    bool clean = reclaimed && page_free(again);
    struct page_magazine_stats after = pages_magazine_stats(SMP_LOCK_BOOT);
    struct page_stats final = pages_stats();
    bool ok = rejected && reclaimed && again == page && clean && after.free_hits == before.free_hits + 1 &&
        after.drained > before.drained && baseline.free_pages == final.free_pages &&
        baseline.allocated_pages == final.allocated_pages;
    console_write(
        ok ? "PASS: page magazine rejected a duplicate free and released backing for an exact window.\n"
           : "FAIL: page magazine ownership, pressure reclaim or counters.\n");
}

bool page_monitor_command(const char *line)
{
    if (word(&line, "pageaudit")) {
        if (*line) {
            console_write("Usage: pageaudit\n");
            return true;
        }
        struct page_audit report;
        if (!pages_audit(&report)) {
            console_write("FAIL: PMM buddy/bitmap accounting.\n");
            return true;
        }
        console_write("PASS: PMM buddy/bitmap accounting.\nBuddy free pages=");
        console_u64(report.buddy_free_pages);
        console_write(" bitmap free pages=");
        console_u64(report.bitmap_free_pages);
        console_write(" largest_order=");
        console_u64(report.largest_order);
        console_write("\n");
        static const char *const kinds[PAGE_KIND_COUNT] = {"free", "kernel", "user", "table", "heap", "dma", "cache"};
        console_write("Page frames");
        for (unsigned kind = 0; kind < PAGE_KIND_COUNT; ++kind) {
            console_write(" ");
            console_write(kinds[kind]);
            console_write("=");
            console_u64(report.kind_pages[kind]);
        }
        struct page_stats pages = pages_stats();
        console_write(" shared=");
        console_u64(report.shared_pages);
        console_write(" cached=");
        console_u64(report.cached_frames);
        console_write(" bad_frees=");
        console_u64(pages.bad_frees);
        if (pages.bad_frees) {
            console_write(" last_bad_free=");
            console_hex(pages.last_bad_free);
        }
        console_write(" frame_bytes=");
        console_u64(PMM_FRAME_BYTES);
        console_write("\n");
        struct page_reclaim_stats reclaim = page_reclaim_stats();
        static const char *const names[] = {
            "free",
            "min",
            "low",
            "high",
            "lowest_free",
            "direct_runs",
            "direct_pages",
            "background_runs",
            "background_pages",
            "direct_failures",
            "user_refusals"};
        const uint64_t values[] = {
            reclaim.free,
            reclaim.min,
            reclaim.low,
            reclaim.high,
            reclaim.lowest_free,
            reclaim.direct_runs,
            reclaim.direct_pages,
            reclaim.background_runs,
            reclaim.background_pages,
            reclaim.direct_failures,
            reclaim.user_refusals};
        console_write("Page reclaim");
        for (unsigned i = 0; i < sizeof(values) / sizeof(*values); ++i) {
            console_write(" ");
            console_write(names[i]);
            console_write("=");
            console_u64(values[i]);
        }
        console_write("\n");
        uint64_t owners, mismatched;
        process_page_owners(&owners, &mismatched);
        console_write(mismatched ? "FAIL: page owners checked=" : "PASS: page owners checked=");
        console_u64(owners);
        console_write(" mismatched=");
        console_u64(mismatched);
        uint64_t audits, faults, audited;
        process_page_owner_stats(&audits, &faults, &audited);
        console_write(" fork_audits=");
        console_u64(audits);
        console_write(" fork_faults=");
        console_u64(faults);
        console_write(" fork_pages=");
        console_u64(audited);
        console_write("\n");
        for (unsigned i = 0; i <= PAGE_POOL_COUNT; ++i) {
            console_write("Buddy pool=");
            console_u64(i);
            console_write(" blocks_by_order=");
            for (unsigned order = 0; order <= PMM_BUDDY_MAX_ORDER; ++order) {
                if (order) { console_write(","); }
                console_u64(report.free_blocks[i][order]);
            }
            console_write("\n");
        }
    } else if (word(&line, "pagerun")) {
        allocate(line, false);
    } else if (word(&line, "compactrun")) {
        compact(line);
    } else if (word(&line, "compacttest")) {
        if (*line) {
            console_write("Usage: compacttest\n");
        } else {
            console_write(
                process_compact_test() ? "PASS: compaction moved private mappings and reserved a contiguous run.\n"
                                       : "FAIL: compaction, mapping contents or cleanup.\n");
        }
    } else if (word(&line, "membench")) {
        if (*line) {
            console_write("Usage: membench\n");
        } else {
            benchmark();
        }
    } else if (word(&line, "cachebench")) {
        if (*line) {
            console_write("Usage: cachebench\n");
        } else {
            cache_benchmark();
        }
    } else if (word(&line, "pagealloc")) {
        allocate(line, true);
    } else if (word(&line, "pcpinfo")) {
        if (*line) {
            console_write("Usage: pcpinfo\n");
        } else {
            magazine_info();
        }
    } else if (word(&line, "pcptest")) {
        if (*line) {
            console_write("Usage: pcptest\n");
        } else {
            magazine_test();
        }
    } else if (word(&line, "pagetrim")) {
        release_pages(line, true);
    } else if (word(&line, "pagefree")) {
        release_pages(line, false);
    } else if (word(&line, "pageslots")) {
        if (*line) {
            console_write("Usage: pageslots\n");
            return true;
        }
        unsigned count = 0;
        for (unsigned i = 0; i < SLOT_COUNT; ++i) {
            if (slots[i].count) {
                inventory(i);
                ++count;
            }
        }
        console_write("Monitor page slots in use=");
        console_u64(count);
        console_write("\n");
    } else if (word(&line, "pagezone")) {
        struct memory_range range;
        if (!zone(&line, &range)) {
            console_write("Usage: pagezone <all|low32|high>\n");
            return true;
        }
        struct page_layout s = page_window_layout(range);
        console_write("managed_pages=");
        console_u64(s.managed);
        console_write(" free_pages=");
        console_u64(s.free);
        console_write(" free_runs=");
        console_u64(s.runs);
        console_write(" largest_run_pages=");
        console_u64(s.largest);
        console_write("\n");
    } else {
        return false;
    }
    return true;
}
