#include "host_assert.h"
#include <string.h>
#include "user_table_fixture.h"
static struct user_tables table;
static uint64_t root[512], original[512];
static struct user_mapping maps[USER_MAPPING_LIMIT];
static unsigned count;
static enum user_mmu_result
rebuild(const uint64_t *kernel, const struct user_mapping *list, unsigned entries, struct memory_range pool)
{
    assert(user_mmu_release(&table, &table_ops));
    return user_mmu_build(&table, kernel, list, entries, pool, &table_ops);
}
static uint64_t *leaf_entry(struct user_tables *t, uint64_t address)
{
    unsigned slot = (address >> 21) & 511;
    for (unsigned i = 0; i < t->count; ++i) {
        if (t->leaves[i].slot == slot) { return &t->leaves[i].page.entries[(address >> 12) & 511]; }
    }
    return NULL;
}
static void seed(void)
{
    memset(root, 0, sizeof(root));
    /* Existing EL1-only identity-map root entries, unchanged by user build.
     * Their child trees need not be dereferenced by the private user walker. */
    root[0] = 0x801003;
    root[1] = 0x802003;
    root[64] = 0x803003;
    root[112] = 0x804003;
    root[511] = 0x805003;
    memcpy(original, root, sizeof(root));
    count = 0;
    for (unsigned i = 0; i < USER_IMAGE_PAGES; ++i) {
        maps[count++] = (struct user_mapping){
            USER_VA_BASE + (uint64_t)i * 4096, 0x40000000 + (uint64_t)i * 4096,
            i == 0      ? USER_PAGE_RX
                : i < 4 ? USER_PAGE_RO
                        : USER_PAGE_RW};
    }
    for (unsigned i = 0; i < USER_STACK_INITIAL_PAGES; ++i) {
        maps[count++] =
            (struct user_mapping){USER_STACK_BASE + (uint64_t)i * 4096, 0x41000000 + (uint64_t)i * 4096, USER_PAGE_RW};
    }
}
/* Raw independent descriptor oracle: AP, PXN, UXN, AttrIndx, AF, SH and nG. */
static uint64_t wanted(enum user_page_kind kind)
{
    uint64_t value = 0x20000000000f47ULL;
    if (kind == USER_PAGE_RX || kind == USER_PAGE_RO) { value |= 0x80; }
    if (kind != USER_PAGE_RX) { value |= 0x40000000000000ULL; }
    return value;
}
static void layout(void)
{
    seed();
    assert(
        rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK && table.ready &&
        table.root.physical == 0x100000);
    assert(!memcmp(root, original, sizeof(root)));
    for (unsigned i = 0; i < 512; ++i) {
        if (i != 128) { assert(table.root.entries[i] == root[i]); }
    }
    assert(
        table.root.entries[128] == 0x102003 && table.middle.entries[0] == 0x104003 &&
        table.middle.entries[2] == 0x106003);
    assert(table.count == 2);
    for (unsigned i = 1; i < 512; ++i) {
        if (i != 2) { assert(!table.middle.entries[i]); }
    }
    for (unsigned i = 0; i < count; ++i) {
        const struct user_mapping *m = &maps[i];
        struct user_translation t = {0};
        uint64_t raw = *leaf_entry(&table, m->virtual_address);
        assert(raw == (m->physical | wanted(m->kind)));
        assert(
            user_mmu_lookup(&table, m->virtual_address + 317, &t) && t.physical == m->physical + 317 &&
            t.kind == m->kind && t.descriptor == raw);
        assert(user_mmu_lookup(&table, m->virtual_address + 4095, &t) && t.physical == m->physical + 4095);
        assert(
            (raw & (1ULL << 6)) && (raw & (1ULL << 53)) && ((raw >> 2) & 7) == 1 && (raw & (1ULL << 10)) &&
            (raw & (1ULL << 11)));
        assert(m->kind == USER_PAGE_RW ? (raw & (1ULL << 54)) && !(raw & (1ULL << 7)) : (raw & (1ULL << 7)) != 0);
    }
    const uint64_t image_end = USER_VA_BASE + USER_IMAGE_PAGES * PAGE_SIZE;
    const uint64_t denied[] = {
        0,
        0x80000,
        0x40000000,
        0x1000000000ULL,
        0x1c00030000ULL,
        USER_VA_BASE - 1,
        image_end,
        USER_HEAP_BASE - 1,
        USER_STACK_BASE - 1,
        USER_STACK_TOP,
        0x8000000000ULL,
        UINT64_MAX};
    for (unsigned i = 0; i < sizeof(denied) / sizeof(denied[0]); ++i) {
        struct user_translation got = {.physical = 0xfeed};
        assert(!user_mmu_lookup(&table, denied[i], &got) && got.physical == 0xfeed);
    }
    maps[USER_IMAGE_PAGES].kind = USER_PAGE_COW;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    struct user_translation cow;
    assert(
        user_mmu_lookup(&table, USER_STACK_BASE, &cow) && cow.kind == USER_PAGE_COW &&
        cow.physical == maps[USER_IMAGE_PAGES].physical && cow.descriptor == (cow.physical | wanted(USER_PAGE_RO)));
    puts(
        "PASS: private user RX/RO/RW and stack pages have exact EL0 AP/PXN/UXN/Normal-NC/AF/nG flags; inherited kernel root unchanged; holes, guard and kernel/device pointers denied");
}
static void invalid(void)
{
    seed();
    assert(user_mmu_build(NULL, root, maps, count, (struct memory_range){0}, &table_ops) == USER_MMU_ARGUMENT);
    assert(rebuild(NULL, maps, count, (struct memory_range){0}) == USER_MMU_ARGUMENT && !table.ready);
    assert(rebuild(root, NULL, count, (struct memory_range){0}) == USER_MMU_ARGUMENT && !table.ready);
    assert(rebuild(root, maps, 0, (struct memory_range){0}) == USER_MMU_ARGUMENT && !table.ready);
    assert(rebuild(root, maps, USER_MAPPING_LIMIT + 1, (struct memory_range){0}) == USER_MMU_ARGUMENT && !table.ready);
    const uint64_t bad_va[] = {
        0,
        1,
        USER_VA_BASE - PAGE_SIZE,
        USER_VA_BASE + 1,
        USER_VA_BASE + USER_IMAGE_PAGES * PAGE_SIZE,
        USER_STACK_LIMIT - PAGE_SIZE,
        USER_STACK_TOP,
        0x8000000000ULL,
        UINT64_MAX};
    for (unsigned i = 0; i < sizeof(bad_va) / sizeof(bad_va[0]); ++i) {
        seed();
        maps[0].virtual_address = bad_va[i];
        assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_ADDRESS && !table.ready);
    }
    const uint64_t bad_pa[] = {0, 1, 0x40000001, UINT64_MAX, 0x0001000000000000ULL};
    for (unsigned i = 0; i < sizeof(bad_pa) / sizeof(bad_pa[0]); ++i) {
        seed();
        maps[0].physical = bad_pa[i];
        assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_ADDRESS && !table.ready);
    }
    seed();
    maps[0].kind = (enum user_page_kind)(USER_PAGE_COW + 1);
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION && !table.ready);
    seed();
    maps[0].kind = USER_PAGE_COW;
    maps[0].virtual_address = USER_VM_BASE;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION && !table.ready);
    seed();
    maps[USER_IMAGE_PAGES].kind = USER_PAGE_RX;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION && !table.ready);
    seed();
    maps[1].physical = maps[0].physical;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_COLLISION && !table.ready);
    seed();
    maps[1].virtual_address = maps[0].virtual_address;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_COLLISION && !table.ready);
    seed();
    root[128] = 1;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_COLLISION && !table.ready);
    assert(root[128] == 1);
    root[128] = 0;
    assert(!memcmp(root, original, sizeof(root)));
    puts(
        "PASS: malformed backing and VA addresses, duplicate user VA/physical aliases, root collision, invalid modes and executable stack refused; failures never publish ready");
}
static void corruption(void)
{
    seed();
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    struct user_translation got;
    uint64_t saved = (*leaf_entry(&table, USER_VA_BASE));
    const unsigned bits[] = {0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 52, 53, 54, 55, 63};
    for (unsigned i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i) {
        (*leaf_entry(&table, USER_VA_BASE)) = saved ^ (1ULL << bits[i]);
        bool ok = user_mmu_lookup(&table, USER_VA_BASE, &got);
        /* Adding UXN to an RX page is the valid, more restrictive RO kind;
         * all other single-bit flag changes here are malformed. */
        if (bits[i] == 54) {
            assert(ok && got.kind == USER_PAGE_RO);
        } else {
            assert(!ok);
        }
    }
    (*leaf_entry(&table, USER_VA_BASE)) = saved;
    table.root.entries[128] ^= 0x1000;
    assert(!user_mmu_lookup(&table, USER_VA_BASE, &got));
    table.root.entries[128] ^= 0x1000;
    table.middle.entries[0] ^= 0x1000;
    assert(!user_mmu_lookup(&table, USER_VA_BASE, &got));
    puts(
        "PASS: user walker rejects malformed permissions and damaged private table links rather than granting broader access");
}
static void staged_replacement(void)
{
    struct user_tables candidate = {0}, saved;
    seed();
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    saved = table;
    uint64_t old = *leaf_entry(&table, USER_VA_BASE);
    for (unsigned i = 0; i < count; ++i) { maps[i].physical += 0x200000; }
    for (unsigned stop = 1; stop <= 4; ++stop) {
        table_fail_on = table_allocations + stop;
        assert(user_mmu_build(&candidate, root, maps, count, (struct memory_range){0}, &table_ops) == USER_MMU_MEMORY);
        assert(!candidate.ready && !memcmp(&table, &saved, sizeof(table)));
        assert(*leaf_entry(&table, USER_VA_BASE) == old);
        unsigned live = 0;
        for (unsigned i = 0; i < TABLE_FIXTURE_PAGES; ++i) { live += table_live[i]; }
        assert(live == 4);
    }
    table_fail_on = 0;
    assert(user_mmu_build(&table, root, maps, count, (struct memory_range){0}, &table_ops) == USER_MMU_ARGUMENT);
    assert(user_mmu_build(&candidate, root, maps, count, (struct memory_range){0}, &table_ops) == USER_MMU_OK);
    assert(candidate.root.physical != table.root.physical && *leaf_entry(&table, USER_VA_BASE) == old);
    assert(user_mmu_release(&table, &table_ops));
    table = candidate;
    struct user_translation t;
    for (unsigned i = 0; i < count; ++i) {
        assert(
            user_mmu_lookup(&table, maps[i].virtual_address, &t) && t.physical == maps[i].physical &&
            t.kind == maps[i].kind);
    }
    assert(!memcmp(root, original, sizeof(root)));
    puts("PASS: sparse tables roll back every failed allocation and keep the active tree intact.");
}
static void dynamic_pages(void)
{
    seed();
    unsigned base = count;
    for (unsigned i = 0; i < USER_HEAP_PAGES; ++i) {
        maps[count++] = (struct user_mapping){USER_HEAP_BASE + i * 4096ULL, 0x42000000 + i * 4096ULL, USER_PAGE_RW};
    }
    assert(count == USER_IMAGE_PAGES + USER_STACK_INITIAL_PAGES + USER_HEAP_PAGES);
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    struct user_translation t;
    for (unsigned i = base; i < count; ++i) {
        assert(
            user_mmu_lookup(&table, maps[i].virtual_address + 4095, &t) && t.physical == maps[i].physical + 4095 &&
            t.kind == USER_PAGE_RW);
        assert(t.descriptor == (maps[i].physical | wanted(USER_PAGE_RW)));
    }
    assert(
        !user_mmu_lookup(&table, USER_HEAP_BASE - 1, &t) && !user_mmu_lookup(&table, USER_HEAP_BASE + 16 * 4096, &t));
    maps[base].kind = USER_PAGE_RX;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION);
    maps[base].kind = USER_PAGE_RO;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION);
    maps[base].kind = USER_PAGE_RW;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    (*leaf_entry(&table, USER_HEAP_BASE)) = maps[base].physical | wanted(USER_PAGE_RX);
    assert(!user_mmu_lookup(&table, USER_HEAP_BASE, &t));
    puts(
        "PASS: all 16 dynamic heap pages have exact private RW/PXN/UXN flags; heap guards, executable/readonly heap mappings and malformed executable heap descriptors refused.");
}
static void vm_pages(void)
{
    seed();
    unsigned base = count;
    for (unsigned i = 0; i < USER_VM_MAPPED_PAGES; ++i) {
        maps[count++] = (struct user_mapping){
            USER_VM_BASE + i * 4096ULL, 0x43000000 + i * 4096ULL, i & 1 ? USER_PAGE_RO : USER_PAGE_RW};
    }
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    struct user_translation t;
    for (unsigned i = base; i < count; ++i) {
        assert(user_mmu_lookup(&table, maps[i].virtual_address, &t));
        assert(t.descriptor == (maps[i].physical | wanted(maps[i].kind)));
    }
    assert(
        !user_mmu_lookup(&table, USER_VM_BASE - 1, &t) &&
        !user_mmu_lookup(&table, USER_VM_BASE + USER_VM_MAPPED_PAGES * 4096ULL, &t));
    assert(table.count == 3);
    maps[base].kind = USER_PAGE_RX;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION);
    puts("PASS: 48 VM pages preserve read/write protection and refuse executable mappings.");
}
static void writeback_pages(void)
{
    seed();
    struct memory_range pool = {0x40000000, PAGE_POOL_USER_PAGES * PAGE_SIZE};
    for (unsigned i = 0; i < count; ++i) { maps[i].physical = pool.base + i * PAGE_SIZE; }
    assert(rebuild(root, maps, count, pool) == USER_MMU_OK);
    struct user_translation t;
    for (unsigned i = 0; i < count; ++i) {
        assert(user_mmu_lookup(&table, maps[i].virtual_address + PAGE_SIZE - 1, &t));
        assert(t.descriptor == (maps[i].physical | ((wanted(maps[i].kind) & ~(7ULL << 2)) | (2ULL << 2))));
    }
    (*leaf_entry(&table, USER_VA_BASE)) ^= 3ULL << 2;
    assert(!user_mmu_lookup(&table, USER_VA_BASE, &t));
    maps[count - 1].physical = pool.base + pool.size;
    assert(rebuild(root, maps, count, pool) == USER_MMU_ADDRESS && !table.ready);
    puts("PASS: write-back user leaves preserve permissions and reject mismatched or out-of-arena backing.");
}
static void stack_extension(void)
{
    seed();
    for (uint64_t va = USER_STACK_LIMIT; va < USER_STACK_BASE; va += PAGE_SIZE) {
        maps[count++] = (struct user_mapping){va, 0x42000000 + va - USER_STACK_LIMIT, USER_PAGE_RW};
    }
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_OK);
    struct user_translation t;
    assert(user_mmu_lookup(&table, USER_STACK_LIMIT, &t) && t.kind == USER_PAGE_RW);
    assert(user_mmu_lookup(&table, USER_STACK_TOP - 1, &t) && t.kind == USER_PAGE_RW);
    assert(!user_mmu_lookup(&table, USER_STACK_LIMIT - 1, &t) && !user_mmu_lookup(&table, USER_STACK_TOP, &t));
    maps[count - 1].kind = USER_PAGE_RX;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_PERMISSION);
    maps[count - 1].kind = USER_PAGE_RW;
    maps[count - 1].virtual_address = USER_STACK_LIMIT - PAGE_SIZE;
    assert(rebuild(root, maps, count, (struct memory_range){0}) == USER_MMU_ADDRESS);
    puts("PASS: extended stack pages stay RW/NX and both guard boundaries stay unmapped.");
}
int main(void)
{
    layout();
    invalid();
    corruption();
    staged_replacement();
    dynamic_pages();
    vm_pages();
    writeback_pages();
    stack_extension();
    assert(user_mmu_release(&table, &table_ops));
    return 0;
}
