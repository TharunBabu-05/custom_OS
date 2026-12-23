#include "platform_boot.h"

static bool valid(struct memory_range r) { return r.size && r.base <= UINT64_MAX - r.size; }

static bool overlaps(struct memory_range a, struct memory_range b)
{ return a.base < b.base + b.size && b.base < a.base + a.size; }

bool platform_boot_valid(const struct platform_boot *boot)
{
    if (!boot || !boot->profile || !boot->firmware || !boot->console_bus || !boot->media || !boot->table_kind ||
        !boot->memory || (boot->table.size ? !valid(boot->table) : boot->table.base != 0)) {
        return false;
    }
    const struct memory_map *m = boot->memory;
    if (!m->ram_count || m->ram_count > MEMORY_MAX_RAM || m->reserved_count > MEMORY_MAX_RESERVED) { return false; }
    for (unsigned i = 0; i < m->ram_count; ++i) {
        if (!valid(m->ram[i])) { return false; }
        for (unsigned j = 0; j < i; ++j) {
            if (overlaps(m->ram[i], m->ram[j])) { return false; }
        }
    }
    for (unsigned i = 0; i < m->reserved_count; ++i) {
        if (!valid(m->reserved[i].range) || !m->reserved[i].reason) { return false; }
    }
    return true;
}

bool platform_boot_arena(const struct platform_boot *boot, struct memory_range arena)
{
    if (!platform_boot_valid(boot) || !valid(arena) || (boot->table.size && overlaps(arena, boot->table))) {
        return false;
    }
    const struct memory_map *m = boot->memory;
    for (unsigned i = 0; i < m->reserved_count; ++i) {
        if (overlaps(arena, m->reserved[i].range)) { return false; }
    }
    for (unsigned i = 0; i < m->ram_count; ++i) {
        struct memory_range ram = m->ram[i];
        if (arena.base >= ram.base && arena.base + arena.size <= ram.base + ram.size) { return true; }
    }
    return false;
}

static void hex(platform_emit emit, uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[19] = "0x";
    for (unsigned i = 0; i < 16; ++i) { text[i + 2] = digits[(value >> (60 - i * 4)) & 15]; }
    text[18] = 0;
    emit(text);
}

void platform_boot_report(platform_emit emit, const struct platform_boot *boot)
{
    emit("PLATFORM_BOOT_V1 profile=");
    emit(boot->profile);
    emit(" firmware=");
    emit(boot->firmware);
    emit(" console=");
    emit(boot->console_bus);
    emit("@");
    hex(emit, boot->console_address);
    emit(" media=");
    emit(boot->media);
    emit(" table=");
    emit(boot->table_kind);
    emit("@");
    hex(emit, boot->table.base);
    emit(" table_bytes=");
    hex(emit, boot->table.size);
    emit(" ram_ranges=");
    hex(emit, boot->memory->ram_count);
    emit(" reserved_ranges=");
    hex(emit, boot->memory->reserved_count);
    emit("\n");
}

void platform_memory_report(platform_emit emit)
{
    struct page_stats pages = pages_stats();
    emit("PLATFORM_MEMORY_V1 managed_bytes=");
    hex(emit, pages.managed_pages * PAGE_SIZE);
    emit(" allocated_bytes=");
    hex(emit, pages.allocated_pages * PAGE_SIZE);
    emit("\n");
}

void platform_device_report(
    platform_emit emit, const char *bus, uint64_t address, uint32_t vendor, uint32_t device, const char *driver)
{
    emit("PLATFORM_DEVICE_V1 bus=");
    emit(bus);
    emit(" address=");
    hex(emit, address);
    emit(" vendor=");
    hex(emit, vendor);
    emit(" device=");
    hex(emit, device);
    emit(" driver=");
    emit(driver ? driver : "unbound");
    emit("\n");
}

static bool result(platform_emit emit, const char *name, enum platform_result state)
{
    emit("PLATFORM_CHECK_V1 ");
    emit(name);
    emit(state == PLATFORM_PASS ? "=PASS\n" : state == PLATFORM_SKIP ? "=SKIP\n" : "=FAIL\n");
    return state != PLATFORM_FAIL;
}

bool platform_bringup(platform_emit emit, const struct platform_ops *ops)
{
    bool ok = result(emit, "console", PLATFORM_PASS);
    uint64_t page;
    struct page_stats before = pages_stats();
    bool allocated = page_alloc(&page);
    if (allocated) {
        volatile uint64_t *word = (void *)(uintptr_t)page;
        const uint64_t pattern = UINT64_C(0x4f75724f532d504d);
        *word = pattern;
        bool matches = *word == pattern;
        allocated = page_free(page) && matches && pages_stats().allocated_pages == before.allocated_pages;
    }
    ok = result(emit, "allocator", allocated ? PLATFORM_PASS : PLATFORM_FAIL) && ok;
    uint64_t before_irq = ops->clock();
    bool irq = ops->timer_irq();
    ok = result(emit, "monotonic", ops->clock() > before_irq ? PLATFORM_PASS : PLATFORM_FAIL) && ok;
    ok = result(emit, "timer-irq", irq ? PLATFORM_PASS : PLATFORM_FAIL) && ok;
    ok = result(emit, "page-permissions", ops->permissions() ? PLATFORM_PASS : PLATFORM_FAIL) && ok;
    return result(emit, "ipi", ops->ipi()) && ok;
}
