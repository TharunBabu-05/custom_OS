#include "ourhv_internal.h"
#include "memory.h"
#include "heap.h"
#include "mmu.h"
#include "sha256.h"
#include "crypto.h"
#include <string.h>

#define IPA_LIMIT (1ULL << 39)
#define LEAF_NC UINT64_C(0x757) /* Normal-NC, inner-shareable, AF, read-only. */
#define LEAF_WB UINT64_C(0x77f)
#define LEAF_RW UINT64_C(0x80)
#define LEAF_XN (UINT64_C(1) << 54)
#define PAGE_MASK (~(PAGE_SIZE - 1))
struct undo_table {
    uint64_t *entry;
    uint64_t physical;
};

static uint64_t physical_table(void)
{
    uint64_t at;
    if (!page_alloc(&at)) { return 0; }
    (void)page_set_kind(at, 1, PAGE_KIND_TABLE, 0);
    page_zero(at);
    return at;
}
static void release_backing(uint64_t at)
{
    if (mmu_user_page(at)) {
        (void)page_release_user(at);
    } else {
        (void)page_free(at);
    }
}
static uint64_t backing_page(unsigned rights, bool prefer_writeback)
{
    uint64_t at;
    if (((rights & HV_RAM_EXEC) || prefer_writeback) &&
        page_pool_alloc(PAGE_POOL_USER, 1, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &at)) {
        (void)page_set_kind(at, 1, PAGE_KIND_USER, 0);
        page_zero(at);
        return at;
    }
    /* Executable backing needs the cache handoff. Large writable guest
     * slots use general RAM, leaving the EL0 pool available to the VMM. */
    if ((rights & HV_RAM_EXEC) || !page_alloc(&at)) { return 0; }
    if (!mmu_dma_buffer(at, PAGE_SIZE)) {
        (void)page_free(at);
        return 0;
    }
    (void)page_set_kind(at, 1, PAGE_KIND_USER, 0);
    page_zero(at);
    return at;
}
bool hv_memory_init(struct hv_memory *mem)
{
    uint64_t root = physical_table();
    if (!root) { return false; }
    mem->tables[mem->table_count++] = root;
    return true;
}

void hv_memory_destroy(struct hv_memory *mem)
{
    for (unsigned i = 0; i < mem->used; ++i) { release_backing(mem->pages[i].physical); }
    for (unsigned i = 0; i < mem->table_count; ++i) { (void)page_free(mem->tables[i]); }
    (void)kfree(mem->pages);
}

static uint64_t *walk(struct hv_memory *mem, uint64_t ipa, struct undo_table undo[HV_TABLES], unsigned *count)
{
    uint64_t *table = (uint64_t *)(uintptr_t)mem->tables[0];
    for (unsigned shift = 30; shift > 12; shift -= 9) {
        uint64_t *entry = &table[(ipa >> shift) & 511];
        if (!*entry) {
            if (mem->table_count == HV_TABLES || *count == HV_TABLES) { return NULL; }
            uint64_t page = physical_table();
            if (!page) { return NULL; }
            undo[(*count)++] = (struct undo_table){entry, page};
            mem->tables[mem->table_count++] = page;
            *entry = page | 3;
        }
        table = (void *)(uintptr_t)(*entry & PAGE_MASK);
    }
    return &table[(ipa >> 12) & 511];
}

static void describe(struct hv_page *page, unsigned rights, bool writable)
{
    uint64_t attributes = mmu_writeback_buffer(page->physical, PAGE_SIZE) ? LEAF_WB : LEAF_NC;
    *page->descriptor = page->physical | attributes | (writable ? LEAF_RW : 0) |
        (rights & (HV_RAM_EXEC | HV_RAM_GUEST_MMU) ? 0 : LEAF_XN);
}

bool hv_map(struct hv_memory *mem, uint64_t ipa, unsigned pages, unsigned rights)
{
    uint64_t span = (uint64_t)pages * PAGE_SIZE;
    if (!pages || pages > HV_PAGES - mem->used || mem->slot_count == HV_SLOTS || ipa % PAGE_SIZE || ipa >= IPA_LIMIT ||
        span > IPA_LIMIT - ipa ||
        (rights != HV_RAM_READ && rights != (HV_RAM_READ | HV_RAM_WRITE) && rights != (HV_RAM_READ | HV_RAM_EXEC) &&
         rights != (HV_RAM_READ | HV_RAM_WRITE | HV_RAM_GUEST_MMU)) ||
        hv_mmio_reserved(ipa, ipa + span)) {
        return false;
    }
    for (unsigned i = 0; i < mem->slot_count; ++i) {
        const struct hv_slot *slot = &mem->slots[i];
        if (ipa < slot->ipa + (uint64_t)slot->count * PAGE_SIZE && ipa + span > slot->ipa) { return false; }
    }
    if (mem->used + pages > mem->capacity) {
        unsigned capacity = mem->capacity ? mem->capacity : 16;
        while (capacity < mem->used + pages) { capacity *= 2; }
        struct hv_page *metadata = krealloc(mem->pages, capacity * sizeof(*metadata));
        if (!metadata) { return false; }
        mem->pages = metadata;
        mem->capacity = capacity;
    }
    struct undo_table undo[HV_TABLES];
    unsigned count = 0, first = mem->used;
    /* Small writable slots remain eligible for the PMM's CoW references. */
    bool prefer_writeback = pages <= 16;
    for (unsigned i = 0; i < pages; ++i) {
        uint64_t *entry = walk(mem, ipa + i * PAGE_SIZE, undo, &count);
        uint64_t physical = entry ? backing_page(rights, prefer_writeback) : 0;
        if (!physical) { goto fail; }
        struct hv_page *page = &mem->pages[mem->used++];
        *page = (struct hv_page){.physical = physical, .descriptor = entry};
        describe(page, rights, false);
    }
    mem->slots[mem->slot_count++] = (struct hv_slot){ipa, first, pages, rights};
    return true;
fail:
    while (mem->used > first) {
        struct hv_page *page = &mem->pages[--mem->used];
        *page->descriptor = 0;
        release_backing(page->physical);
    }
    while (count) {
        const struct undo_table *item = &undo[--count];
        *item->entry = 0;
        --mem->table_count;
        (void)page_free(item->physical);
    }
    return false;
}

struct hv_page *hv_page_at(struct hv_memory *mem, uint64_t ipa, unsigned *rights)
{
    for (unsigned i = 0; i < mem->slot_count; ++i) {
        const struct hv_slot *s = &mem->slots[i];
        if (ipa >= s->ipa && (ipa - s->ipa) / PAGE_SIZE < s->count) {
            *rights = s->rights;
            return &mem->pages[s->first + (ipa - s->ipa) / PAGE_SIZE];
        }
    }
    return NULL;
}

static bool private_page(struct hv_page *p, unsigned rights)
{
    if (page_references(p->physical) > 1) {
        uint64_t next = backing_page(rights, mmu_user_page(p->physical));
        if (!next) { return false; }
        uint64_t old = p->physical;
        memcpy((void *)(uintptr_t)next, (void *)(uintptr_t)old, PAGE_SIZE);
        p->physical = next;
        describe(p, rights, false);
        if (!page_release_user(old)) { return false; }
    }
    p->dirty = true;
    describe(p, rights, (rights & HV_RAM_WRITE) != 0);
    return true;
}

bool hv_write_fault(struct hv_memory *mem, uint64_t ipa)
{
    unsigned rights;
    struct hv_page *p = hv_page_at(mem, ipa, &rights);
    return p && (rights & HV_RAM_WRITE) && !(*p->descriptor & LEAF_RW) && private_page(p, rights);
}

static bool range(struct hv_memory *mem, uint64_t ipa, size_t bytes, bool write, bool privileged)
{
    if (ipa >= IPA_LIMIT || bytes > IPA_LIMIT - ipa) { return false; }
    while (bytes) {
        unsigned rights;
        if (!hv_page_at(mem, ipa, &rights) || (write && !privileged && !(rights & HV_RAM_WRITE))) { return false; }
        size_t part = PAGE_SIZE - (ipa & (PAGE_SIZE - 1));
        if (part > bytes) { part = bytes; }
        ipa += part;
        bytes -= part;
    }
    return true;
}

bool hv_guest_range(struct hv_memory *mem, uint64_t ipa, size_t bytes, bool write)
{ return range(mem, ipa, bytes, write, false); }

bool hv_memory_copy(struct hv_memory *mem, uint64_t ipa, void *buffer, size_t bytes, bool write, bool privileged)
{
    if (!range(mem, ipa, bytes, write, privileged)) { return false; }
    unsigned char *data = buffer;
    while (bytes) {
        unsigned rights;
        struct hv_page *page = hv_page_at(mem, ipa, &rights);
        size_t off = ipa & (PAGE_SIZE - 1), part = PAGE_SIZE - off;
        if (part > bytes) { part = bytes; }
        void *vm = (void *)(uintptr_t)(page->physical + off);
        if (write) {
            if (!private_page(page, rights)) { return false; }
            vm = (void *)(uintptr_t)(page->physical + off);
            memcpy(vm, data, part);
            if (rights & (HV_RAM_EXEC | HV_RAM_GUEST_MMU)) { mmu_clean_user_code(page->physical); }
        } else {
            memcpy(data, vm, part);
        }
        data += part;
        ipa += part;
        bytes -= part;
    }
    return true;
}

struct digest_bucket {
    uint64_t physical;
    struct hv_page *page;
    unsigned char hash[32];
};
static struct digest_bucket buckets[256];
static void hash_frame(uint64_t physical, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, (void *)(uintptr_t)physical, PAGE_SIZE);
    sha256_final(&hash, digest);
}
unsigned hv_merge_memory(struct hv_memory *a, struct hv_memory *b, unsigned limit)
{
    memset(buckets, 0, sizeof(buckets));
    for (unsigned i = 0; i < a->slot_count; ++i) {
        const struct hv_slot *slot = &a->slots[i];
        if (!(slot->rights & HV_RAM_WRITE) || (slot->rights & HV_RAM_GUEST_MMU)) { continue; }
        for (unsigned j = 0; j < slot->count; ++j) {
            struct hv_page *page = &a->pages[slot->first + j];
            unsigned char hash[32];
            if (!mmu_user_page(page->physical)) { continue; }
            hash_frame(page->physical, hash);
            struct digest_bucket *bucket = &buckets[hash[0]];
            bucket->physical = page->physical;
            bucket->page = page;
            memcpy(bucket->hash, hash, sizeof(hash));
        }
    }
    unsigned total = 0;
    for (unsigned i = 0; i < b->slot_count && total < limit; ++i) {
        const struct hv_slot *slot = &b->slots[i];
        if (!(slot->rights & HV_RAM_WRITE) || (slot->rights & HV_RAM_GUEST_MMU)) { continue; }
        for (unsigned j = 0; j < slot->count && total < limit; ++j) {
            struct hv_page *page = &b->pages[slot->first + j];
            unsigned char hash[32];
            if (!mmu_user_page(page->physical)) { continue; }
            hash_frame(page->physical, hash);
            const struct digest_bucket *match = &buckets[hash[0]];
            if (!match->physical || page->physical == match->physical ||
                !crypto_equal(hash, match->hash, sizeof(hash)) ||
                !crypto_equal(
                    (const void *)(uintptr_t)page->physical, (const void *)(uintptr_t)match->physical, PAGE_SIZE) ||
                !page_retain(match->physical)) {
                continue;
            }
            uint64_t prior = page->physical;
            page->physical = match->physical;
            describe(match->page, slot->rights, false);
            describe(page, slot->rights, false);
            if (page_release_user(prior)) { ++total; }
        }
    }
    return total;
}
