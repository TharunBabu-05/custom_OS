/* Build and validate a private user table below a kernel root. The
 * architecture supplies its leaf attributes and physical address limit. */
#define ROOT_SLOT ((USER_VA_BASE >> 30) & 511)
_Static_assert(
    USER_VM_BASE - USER_VA_BASE + USER_VM_REGIONS * USER_VM_REGION_PAGES * PAGE < 1ULL << 30 &&
        USER_STACK_TOP - USER_VA_BASE < 1ULL << 30,
    "user arenas must fit their private root slot");
#ifdef USER_MMU_FOUR_LEVELS
#define UPPER_SLOT ((USER_VA_BASE >> 39) & 511)
_Static_assert(
    ((USER_MMAP_BASE + USER_MMAP_SIZE - 1) >> 39) == (USER_VA_BASE >> 39), "user arenas cross a PML4 slot");

static const uint64_t *kernel_directory(const uint64_t *root)
{
    uint64_t entry = root[UPPER_SLOT];
    return (entry & 7) == 7 && arch_user_pte_executable(entry) && !arch_user_pte_is_block(entry)
        ? (const uint64_t *)(uintptr_t)arch_user_pte_physical(entry) : NULL;
}
#else
static const uint64_t *kernel_directory(const uint64_t *root) { return root; }
#endif
static bool aligned(uint64_t p) { return !(p & (PAGE - 1)); }
static bool physical_page(uint64_t p) { return p && aligned(p) && p <= ADDRESS_MASK; }
static bool image_page(uint64_t va) { return va >= USER_VA_BASE && va - USER_VA_BASE < USER_IMAGE_PAGES * PAGE; }
static bool user_page(uint64_t va)
{
    return aligned(va) &&
        (image_page(va) || (va >= USER_STACK_LIMIT && va < USER_STACK_TOP) ||
         (va >= USER_STACK_ASLR_BASE && va - USER_STACK_ASLR_BASE < (USER_ASLR_SLOTS + USER_STACK_PAGES) * PAGE) ||
         (va >= USER_HEAP_ASLR_BASE && va - USER_HEAP_ASLR_BASE < (USER_ASLR_SLOTS + USER_HEAP_PAGES) * PAGE) ||
         (va >= USER_HEAP_BASE && va - USER_HEAP_BASE < USER_HEAP_PAGES * PAGE) || user_vm_address(va));
}
static bool allows(uint64_t va, enum user_page_kind kind)
{
    if (user_vm_address(va)) { return kind == USER_PAGE_RO || kind == USER_PAGE_RW; }
    return image_page(va) || kind == USER_PAGE_RW || kind == USER_PAGE_COW;
}
static bool in_pool(struct memory_range pool, uint64_t base)
{ return base >= pool.base && pool.size >= PAGE && base - pool.base <= pool.size - PAGE; }
bool user_mmu_release(struct user_tables *tables, const struct user_table_ops *ops)
{
    bool good = true;
    for (unsigned i = 0; i < tables->count; ++i) {
        uint64_t physical = tables->leaves[i].page.physical;
        if (physical) { good = ops->release(physical) && good; }
    }
    if (tables->middle.physical) { good = ops->release(tables->middle.physical) && good; }
    if (tables->directory.physical) { good = ops->release(tables->directory.physical) && good; }
    if (tables->root.physical) { good = ops->release(tables->root.physical) && good; }
    *tables = (struct user_tables){0};
    return good;
}

static enum user_mmu_result take_page(
    struct user_table_page *page, const struct user_table_ops *ops, const struct user_tables *tree,
    const uint64_t *root, const struct user_mapping *maps, unsigned count)
{
    struct user_table_page next = {0};
    if (!ops->allocate(&next)) { return USER_MMU_MEMORY; }
    /* Treat a broken allocator as unverified ownership. A possible alias
     * must never be cleared or returned to the allocator here. */
    if (!physical_page(next.physical) || !next.entries || !aligned((uintptr_t)next.entries) || next.entries == root ||
        (tree->writeback.size && in_pool(tree->writeback, next.physical)) || next.physical == tree->root.physical ||
        next.entries == kernel_directory(root) || next.physical == tree->directory.physical ||
        next.physical == tree->middle.physical) {
        return USER_MMU_RELEASE;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (maps[i].physical == next.physical) { return USER_MMU_RELEASE; }
    }
    for (unsigned i = 0; i < tree->count; ++i) {
        if (tree->leaves[i].page.physical == next.physical) { return USER_MMU_RELEASE; }
    }
    for (unsigned i = 0; i < 512; ++i) { next.entries[i] = 0; }
    *page = next;
    return USER_MMU_OK;
}

static unsigned leaf_index(const struct user_tables *tables, unsigned slot)
{
    for (unsigned i = 0; i < tables->count; ++i) {
        if (tables->leaves[i].slot == slot) { return i; }
    }
    return tables->count;
}

enum user_mmu_result user_mmu_build(
    struct user_tables *out, const uint64_t root[512], const struct user_mapping *maps, unsigned count,
    struct memory_range writeback, const struct user_table_ops *ops)
{
    if (!out || out->root.physical || !root || !maps || !count || count > USER_MAPPING_LIMIT || !ops ||
        !ops->allocate || !ops->release) {
        return USER_MMU_ARGUMENT;
    }
    if (writeback.size &&
        (!physical_page(writeback.base) || !aligned(writeback.size) ||
         writeback.size - PAGE > ADDRESS_MASK - writeback.base)) {
        return USER_MMU_ADDRESS;
    }
    /* A private root cannot hide an existing kernel range. The existing
     * identity profile maps RAM/devices below this otherwise-empty slot. */
    const uint64_t *source = kernel_directory(root);
    if (!source) { return USER_MMU_ADDRESS; }
    if (source[ROOT_SLOT]) { return USER_MMU_COLLISION; }
    for (unsigned i = 0; i < count; ++i) {
        const struct user_mapping *m = &maps[i];
        if (!user_page(m->virtual_address) || !physical_page(m->physical) ||
            (writeback.size && !in_pool(writeback, m->physical))) {
            return USER_MMU_ADDRESS;
        }
        if ((unsigned)m->kind > USER_PAGE_COW) { return USER_MMU_PERMISSION; }
        if (!allows(m->virtual_address, m->kind)) { return USER_MMU_PERMISSION; }
        for (unsigned j = 0; j < i; ++j) {
            if (m->virtual_address == maps[j].virtual_address || m->physical == maps[j].physical) {
                return USER_MMU_COLLISION;
            }
        }
    }
    struct user_tables tree = {.writeback = writeback};
    enum user_mmu_result result = take_page(&tree.root, ops, &tree, root, maps, count);
    if (result != USER_MMU_OK) { goto fail; }
#ifdef USER_MMU_FOUR_LEVELS
    result = take_page(&tree.directory, ops, &tree, root, maps, count);
    if (result != USER_MMU_OK) { goto fail; }
#endif
    result = take_page(&tree.middle, ops, &tree, root, maps, count);
    if (result != USER_MMU_OK) { goto fail; }
    for (unsigned i = 0; i < 512; ++i) { tree.root.entries[i] = root[i]; }
    uint64_t *directory = user_mmu_directory(&tree);
#ifdef USER_MMU_FOUR_LEVELS
    for (unsigned i = 0; i < 512; ++i) { directory[i] = source[i]; }
    tree.root.entries[UPPER_SLOT] = arch_user_pte_table(tree.directory.physical);
#endif
    directory[ROOT_SLOT] = arch_user_pte_table(tree.middle.physical);
    for (unsigned i = 0; i < count; ++i) {
        const struct user_mapping *m = &maps[i];
        unsigned slot = (m->virtual_address >> 21) & 511, leaf = leaf_index(&tree, slot);
        if (leaf == tree.count) {
            if (leaf == USER_LEAF_LIMIT) {
                result = USER_MMU_MEMORY;
                goto fail;
            }
            struct user_table_page *page = &tree.leaves[leaf].page;
            result = take_page(page, ops, &tree, root, maps, count);
            if (result != USER_MMU_OK) { goto fail; }
            tree.leaves[leaf].slot = slot;
            ++tree.count;
            tree.middle.entries[slot] = arch_user_pte_table(page->physical);
        }
        tree.leaves[leaf].page.entries[(m->virtual_address >> 12) & 511] =
            user_leaf_descriptor(m->physical, m->kind, writeback.size != 0);
    }
    tree.ready = true;
    *out = tree;
    return USER_MMU_OK;
fail:
    return user_mmu_release(&tree, ops) ? result : USER_MMU_RELEASE;
}
bool user_mmu_lookup(const struct user_tables *t, uint64_t va, struct user_translation *out)
{
    if (!t || !out || !t->ready || t->count > USER_LEAF_LIMIT || !user_page(va & ~(PAGE - 1))) { return false; }
#ifdef USER_MMU_FOUR_LEVELS
    if (t->root.entries[UPPER_SLOT] != arch_user_pte_table(t->directory.physical)) { return false; }
#endif
    unsigned slot = (va >> 21) & 511, leaf = leaf_index(t, slot);
    if (leaf == t->count || user_mmu_directory(t)[ROOT_SLOT] != arch_user_pte_table(t->middle.physical) ||
        t->middle.entries[slot] != arch_user_pte_table(t->leaves[leaf].page.physical)) {
        return false;
    }
    uint64_t raw = t->leaves[leaf].page.entries[(va >> 12) & 511];
    uint64_t base = arch_user_pte_physical(raw);
    if (!physical_page(base) || (t->writeback.size && !in_pool(t->writeback, base))) { return false; }
    const enum user_page_kind kinds[] = {USER_PAGE_RX, USER_PAGE_RO, USER_PAGE_RW, USER_PAGE_COW};
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        if (!allows(va, kinds[i])) { continue; }
        if (raw == user_leaf_descriptor(base, kinds[i], t->writeback.size != 0)) {
            *out = (struct user_translation){base + (va & (PAGE - 1)), raw, kinds[i]};
            return true;
        }
    }
    return false;
}
const char *user_mmu_result_text(enum user_mmu_result r)
{
    static const char *const messages[] = {
        "ok",
        "invalid user table argument",
        "invalid user/backing/table address",
        "user mapping collision",
        "invalid user permission",
        "user table allocation failed",
        "user table ownership unverified"};
    return (unsigned)r < sizeof(messages) / sizeof(messages[0]) ? messages[r] : "unknown user MMU error";
}
