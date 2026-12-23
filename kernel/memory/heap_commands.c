#include "heap.h"
#include "memory.h"
#include "console.h"
#include "mmu.h"
static void *slots[16];
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool prefix(const char *p, const char *q)
{
    while (*q) {
        if (*p++ != *q++) { return false; }
    }
    return true;
}
static bool decimal(const char *p, size_t limit, size_t *out)
{
    if (!*p) { return false; }
    size_t v = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || v > limit / 10 || (v == limit / 10 && (unsigned)(*p - '0') > limit % 10)) {
            return false;
        }
        v = v * 10 + (unsigned)(*p - '0');
    }
    *out = v;
    return true;
}
static void information(void)
{
    struct heap_stats s = heap_get_stats();
    console_write("Kernel heap: ");
    console_write(
        !s.ready           ? "disabled"
            : s.poisoned   ? "FAILED (PMM ownership/release error)"
            : heap_check() ? "ready"
                           : "INVALID metadata");
    console_write("\npages=");
    console_u64(s.pages);
    console_write(" objects=");
    console_u64(s.objects);
    console_write(" capacity_bytes=");
    console_u64(s.capacity_bytes);
    console_write("\nBacking RAM: ");
    console_memory_size((uint64_t)s.pages * PAGE_SIZE);
    console_write("\npeak_pages=");
    console_u64(s.peak_pages);
    console_write(" peak_objects=");
    console_u64(s.peak_objects);
    console_write(" allocations=");
    console_u64(s.allocations);
    console_write(" frees=");
    console_u64(s.frees);
    console_write(" failures=");
    console_u64(s.failures);
    console_write(" rejected_frees=");
    console_u64(s.rejected_frees);
    console_write("\n");
    console_write("metadata_failures=");
    console_u64(s.metadata_failures);
    console_write(" backing_failures=");
    console_u64(s.backing_failures);
    console_write("\n");
    for (unsigned i = 0; i < HEAP_CLASSES; ++i) {
        if (s.classes[i].pages) {
            console_write("class_bytes=");
            console_u64(s.classes[i].size);
            console_write(" pages=");
            console_u64(s.classes[i].pages);
            console_write(" objects=");
            console_u64(s.classes[i].objects);
            console_write("\n");
        }
    }
    console_write("run_pages=");
    console_u64(s.run_pages);
    console_write(" run_objects=");
    console_u64(s.run_objects);
    console_write("\nmetadata_pages=");
    console_u64(s.metadata_pages);
    console_write(" virtual_pages=");
    console_u64(s.virtual_pages);
    console_write(" virtual_objects=");
    console_u64(s.virtual_objects);
    console_write("\n16-byte alignment. Capacity counts rounded live buffers. Empty backing returns to PMM.\nMMU ");
    console_write(mmu_enabled() ? "on" : "off");
    console_write("; kernel thread context only.\n");
}
static void test(void)
{
    struct heap_stats before = heap_get_stats();
    struct page_stats pbefore = pages_stats();
    if (!heap_check()) {
        console_write("Heap test unavailable: heap disabled or invalid.\n");
        return;
    }
    const unsigned sizes[] = {1, 17, 33, 65, 129, 257, 513, 1025, 2049, 4096, 4097};
    void *blocks[sizeof(sizes) / sizeof(sizes[0])] = {0};
    bool good = true;
    const unsigned count = sizeof(sizes) / sizeof(sizes[0]);
    for (unsigned i = 0; i < count; ++i) {
        blocks[i] = kmalloc(sizes[i]);
        if (!blocks[i] || ((uintptr_t)blocks[i] & 15)) {
            good = false;
            break;
        }
        unsigned char *p = blocks[i];
        size_t cap = heap_usable_size(p);
        for (size_t j = 0; j < cap; ++j) {
            if (p[j]) { good = false; }
            p[j] = (unsigned char)(i + j + 1);
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (blocks[i]) {
            const unsigned char *p = blocks[i];
            size_t cap = heap_usable_size(p);
            for (size_t j = 0; j < cap; ++j) {
                if (p[j] != (unsigned char)(i + j + 1)) { good = false; }
            }
        }
    }
    if (blocks[0]) {
        void *old = blocks[0];
        if (kfree((unsigned char *)old + 1)) { good = false; }
        void *grown = krealloc(old, 200);
        if (!grown) {
            good = false;
        } else {
            const unsigned char *p = grown;
            for (unsigned j = 0; j < 16; ++j) {
                if (p[j] != (unsigned char)(j + 1)) { good = false; }
            }
            blocks[0] = grown;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (blocks[i] && !kfree(blocks[i])) { good = false; }
    }
    struct heap_stats after = heap_get_stats();
    struct page_stats pafter = pages_stats();
    good = good && heap_check() && before.pages == after.pages && before.objects == after.objects &&
        before.capacity_bytes == after.capacity_bytes && pbefore.free_pages == pafter.free_pages &&
        pbefore.allocated_pages == pafter.allocated_pages;
    console_write(
        good ? "PASS: heap alignment/zeroing/patterns/realloc/invalid free; live buffers and PMM pages restored.\n"
             : "FAIL: kernel heap test.\n");
}

static bool slab_scale_test(void)
{
    void *slabs[160];
    unsigned count = 0;
    for (; count < sizeof(slabs) / sizeof(slabs[0]); ++count) {
        slabs[count] = kmalloc(PAGE_SIZE);
        if (!slabs[count]) { break; }
        *(unsigned *)slabs[count] = count + 1;
    }
    bool ok = count == sizeof(slabs) / sizeof(slabs[0]) && heap_check();
    for (unsigned i = 0; i < count; ++i) {
        bool pattern = *(unsigned *)slabs[i] == i + 1;
        ok = kfree(slabs[i]) && pattern && ok;
    }
    return ok;
}

static uint64_t translate(uintptr_t va, bool user)
{
    uint64_t par;
    if (user) {
        __asm__ volatile("at s1e0r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    } else {
        __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    }
    return par;
}

static bool virtual_test(unsigned *gaps)
{
    size_t bytes = 3 * 1024 * 1024 + PAGE_SIZE;
    struct heap_stats baseline = heap_get_stats();
    unsigned char *buffer = kvmalloc(bytes);
    if (!buffer) { return false; }
    uintptr_t original = (uintptr_t)buffer;
    struct heap_stats active = heap_get_stats();
    bool ok = active.virtual_pages == baseline.virtual_pages + bytes / PAGE_SIZE &&
        (translate(original, true) & 0x7f) == 0x1f && !kfree(buffer + PAGE_SIZE);
    uint64_t previous = 0;
    for (size_t offset = 0; ok && offset < bytes; offset += PAGE_SIZE) {
        uint64_t par = translate((uintptr_t)(buffer + offset), false);
        if ((par & 1) || buffer[offset] || buffer[offset + PAGE_SIZE - 1]) {
            ok = false;
            break;
        }
        uint64_t physical = par & MMU_OUTPUT_MASK;
        if (offset && physical != previous + PAGE_SIZE) { ++*gaps; }
        previous = physical;
        buffer[offset] = (unsigned char)(offset / PAGE_SIZE);
        buffer[offset + PAGE_SIZE - 1] = 0x79;
    }
    if (ok && krealloc(buffer, SIZE_MAX)) { ok = false; }
    if (ok) {
        unsigned char *grown = krealloc(buffer, bytes + 2 * PAGE_SIZE);
        if (!grown) {
            ok = false;
        } else {
            buffer = grown;
            ok = (translate(original, false) & 1) && !buffer[bytes] && !buffer[bytes + 2 * PAGE_SIZE - 1];
            for (size_t offset = 0; ok && offset < bytes; offset += PAGE_SIZE) {
                ok = buffer[offset] == (unsigned char)(offset / PAGE_SIZE) && buffer[offset + PAGE_SIZE - 1] == 0x79;
            }
        }
    }
    uintptr_t released = (uintptr_t)buffer;
    return kfree(buffer) && (translate(released, false) & 1) && ok;
}

static void test_virtual_heap(void)
{
    if (!mmu_enabled()) {
        console_write("Heap VM test requires mmuinit.\n");
        return;
    }
    struct heap_stats before = heap_get_stats();
    struct page_stats pages = pages_stats();
    unsigned gaps = 0;
    bool ok = slab_scale_test() && virtual_test(&gaps);
    struct heap_stats after = heap_get_stats();
    struct page_stats final = pages_stats();
    ok = ok && heap_check() && before.pages == after.pages && before.objects == after.objects &&
        before.metadata_pages == after.metadata_pages && before.virtual_pages == after.virtual_pages &&
        pages.free_pages == final.free_pages && pages.allocated_pages == final.allocated_pages;
    console_write("Heap virtual buffer physical discontinuities=");
    console_u64(gaps);
    console_write("\n");
    console_write(
        ok ? "PASS: dynamic slabs, multi-megabyte kernel VM, EL0 denial, realloc and complete PMM cleanup.\n"
           : "FAIL: dynamic slab or kernel VM test.\n");
}

static void test_heap_blocks(void)
{
    enum { BLOCK_BYTES = 2 * 1024 * 1024 };
    if (!mmu_enabled()) {
        console_write("Heap block test requires mmuinit.\n");
        return;
    }
    unsigned tables = mmu_heap_table_pages();
    struct page_stats baseline = pages_stats();
    unsigned char *buffer = kvmalloc(BLOCK_BYTES);
    bool ok = false;
    if (buffer) {
        uintptr_t address = (uintptr_t)buffer;
        uint64_t first = translate(address, false), last = translate(address + BLOCK_BYTES - 1, false);
        ok = !(address % BLOCK_BYTES) && !(first & 1) && !(last & 1) && !((first & MMU_OUTPUT_MASK) % BLOCK_BYTES) &&
            (last & MMU_OUTPUT_MASK) == (first & MMU_OUTPUT_MASK) + BLOCK_BYTES - PAGE_SIZE &&
            mmu_heap_table_pages() == tables;
        buffer[0] = 31;
        buffer[BLOCK_BYTES - 1] = 63;
        ok = kfree(buffer) && (translate(address, false) & 1) && ok;
        ok = ok && pages_stats().free_pages == baseline.free_pages;
    }
    console_write(ok ? "PASS: kernel heap L2 block and backing released.\n" : "FAIL: kernel heap block allocation.\n");
}

bool heap_command(const char *line)
{
    if (same(line, "heapinfo")) {
        information();
        return true;
    }
    if (same(line, "heaptest")) {
        test();
        return true;
    }
    if (same(line, "heapvmtest")) {
        test_virtual_heap();
        return true;
    }
    if (same(line, "heapblocktest")) {
        test_heap_blocks();
        return true;
    }
    if (same(line, "heapalloc") || prefix(line, "heapalloc ")) {
        size_t bytes;
        if (!prefix(line, "heapalloc ") || !decimal(line + 10, PMM_ADDRESS_LIMIT, &bytes) || !bytes) {
            console_write("Usage: heapalloc <bytes>\n");
            return true;
        }
        unsigned slot = 0;
        while (slot < 16 && slots[slot]) { ++slot; }
        if (slot == 16) {
            console_write("Heap monitor slots full; use heapfree <slot>.\n");
            return true;
        }
        void *p = kmalloc(bytes);
        if (!p) {
            console_write("Heap allocation unavailable, exhausted or invalid size.\n");
            return true;
        }
        slots[slot] = p;
        console_write("Heap slot=");
        console_u64(slot);
        console_write(" requested=");
        console_u64(bytes);
        console_write(" capacity=");
        console_u64(heap_usable_size(p));
        console_write(" address=");
        console_hex((uintptr_t)p);
        console_write("\n");
        return true;
    }
    if (same(line, "heapfree") || prefix(line, "heapfree ")) {
        size_t slot;
        if (!prefix(line, "heapfree ") || !decimal(line + 9, 15, &slot) || !slots[slot]) {
            console_write("Invalid or unallocated heap slot.\n");
            return true;
        }
        if (!kfree(slots[slot])) {
            console_write("Heap release rejected.\n");
            return true;
        }
        slots[slot] = NULL;
        console_write("Freed heap slot=");
        console_u64(slot);
        console_write("\n");
        return true;
    }
    return false;
}
