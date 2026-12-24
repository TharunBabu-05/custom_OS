#include "memory.h"

static bool claim_arena(
    struct memory_map *map, uint64_t bytes, uint64_t alignment, uint64_t limit, const char *reason, uint64_t *physical)
{
    if (!map || !physical || !map->ram_count || map->ram_count > MEMORY_MAX_RAM ||
        map->reserved_count >= MEMORY_MAX_RESERVED) {
        return false;
    }
    uint64_t previous = 0;
    for (unsigned i = 0; i < map->ram_count; ++i) {
        struct memory_range r = map->ram[i];
        if (!r.size || r.base > UINT64_MAX - r.size || (i && r.base < previous)) { return false; }
        previous = r.base + r.size;
    }
    for (unsigned i = 0; i < map->reserved_count; ++i) {
        struct memory_range r = map->reserved[i].range;
        if (!r.size || r.base > UINT64_MAX - r.size) { return false; }
    }
    for (unsigned i = 0; i < map->ram_count; ++i) {
        uint64_t at = map->ram[i].base, end = at + map->ram[i].size;
        if (end > limit) { end = limit; }
        uint64_t mask = alignment - 1;
        if (at > UINT64_MAX - mask) { continue; }
        at = (at + mask) & ~mask;
        if (!at) { at = alignment; }
        while (at < end) {
            uint64_t blocked = at, next = end;
            for (unsigned j = 0; j < map->reserved_count; ++j) {
                struct memory_range r = map->reserved[j].range;
                uint64_t stop = r.base + r.size;
                if (r.base <= at && stop > blocked) {
                    blocked = stop;
                } else if (r.base > at && r.base < next) {
                    next = r.base;
                }
            }
            if (blocked > at) {
                if (blocked > UINT64_MAX - mask) { break; }
                at = (blocked + mask) & ~mask;
                continue;
            }
            if (next - at >= bytes) {
                if (!memory_reserve(map, at, bytes, reason)) { return false; }
                *physical = at;
                return true;
            }
            if (next >= end || next > UINT64_MAX - mask) { break; }
            at = (next + mask) & ~mask;
        }
    }
    return false;
}

size_t memory_pmm_workspace_bytes(const struct memory_map *map)
{
    if (!map || !map->ram_count || map->ram_count > MEMORY_MAX_RAM) { return 0; }
    uint64_t previous_end = 0, pages = 0;
    for (unsigned i = 0; i < map->ram_count; ++i) {
        struct memory_range ram = map->ram[i];
        if (!ram.size || ram.base > UINT64_MAX - ram.size || ram.base < previous_end) { return 0; }
        previous_end = ram.base + ram.size;
        uint64_t first = ram.base / PAGE_SIZE + (ram.base % PAGE_SIZE != 0);
        uint64_t end = (previous_end < PMM_ADDRESS_LIMIT ? previous_end : PMM_ADDRESS_LIMIT) / PAGE_SIZE;
        if (first < end) { pages += end - first; }
    }
    return pages ? (size_t)((PMM_BITMAP_BYTES + pages * PMM_FRAME_BYTES + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)) : 0;
}

bool memory_claim_pmm(struct memory_map *map, uint64_t *physical)
{
    size_t bytes = memory_pmm_workspace_bytes(map);
    return bytes && claim_arena(map, bytes, PAGE_SIZE, PMM_ADDRESS_LIMIT, "physical page allocator", physical);
}

bool memory_claim_cache_pools(struct memory_map *map)
{
    if (!map || map->pools[PAGE_POOL_DMA].size || map->pools[PAGE_POOL_HEAP].size) { return false; }
    const uint64_t bytes = PAGE_POOL_PAGES * PAGE_SIZE, alignment = PAGE_POOL_ALIGNMENT_PAGES * PAGE_SIZE;
    unsigned count = map->reserved_count;
    uint64_t dma, heap;
    if (!claim_arena(map, bytes, alignment, 1ULL << 32, "non-cacheable DMA pool", &dma) ||
        !claim_arena(map, bytes, alignment, PMM_ADDRESS_LIMIT, "write-back heap pool", &heap)) {
        map->reserved_count = count;
        return false;
    }
    map->pools[PAGE_POOL_DMA] = (struct memory_range){dma, bytes};
    map->pools[PAGE_POOL_HEAP] = (struct memory_range){heap, bytes};
    return true;
}

bool memory_claim_user_pool(struct memory_map *map)
{
    if (!map || !map->pools[PAGE_POOL_HEAP].size || !map->pools[PAGE_POOL_DMA].size ||
        map->pools[PAGE_POOL_USER].size) {
        return false;
    }
    const uint64_t bytes = PAGE_POOL_USER_PAGES * PAGE_SIZE;
    uint64_t base;
    if (!claim_arena(
            map, bytes, PAGE_POOL_ALIGNMENT_PAGES * PAGE_SIZE, PMM_ADDRESS_LIMIT, "write-back EL0 pool", &base)) {
        return false;
    }
    map->pools[PAGE_POOL_USER] = (struct memory_range){base, bytes};
    return true;
}

bool memory_reserve(struct memory_map *map, uint64_t base, uint64_t size, const char *reason)
{
    if (!map || !size || base > UINT64_MAX - size || !reason || map->reserved_count >= MEMORY_MAX_RESERVED) {
        return false;
    }
    map->reserved[map->reserved_count++] = (struct memory_reservation){{base, size}, reason};
    return true;
}
bool memory_normalize(struct memory_map *map)
{
    if (!map || !map->ram_count || map->ram_count > MEMORY_MAX_RAM || map->reserved_count > MEMORY_MAX_RESERVED) {
        return false;
    }
    for (unsigned i = 0; i < map->ram_count; ++i) {
        if (!map->ram[i].size || map->ram[i].base > UINT64_MAX - map->ram[i].size) { return false; }
        for (unsigned j = i; j && map->ram[j].base < map->ram[j - 1].base; --j) {
            struct memory_range temp = map->ram[j];
            map->ram[j] = map->ram[j - 1];
            map->ram[j - 1] = temp;
        }
    }
    unsigned count = 0;
    for (unsigned i = 0; i < map->ram_count; ++i) {
        struct memory_range r = map->ram[i];
        if (count && r.base <= map->ram[count - 1].base + map->ram[count - 1].size) {
            uint64_t end = r.base + r.size, old_end = map->ram[count - 1].base + map->ram[count - 1].size;
            if (end > old_end) { map->ram[count - 1].size = end - map->ram[count - 1].base; }
        } else {
            map->ram[count++] = r;
        }
    }
    map->ram_count = count;
    map->ram_bytes = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (map->ram_bytes > UINT64_MAX - map->ram[i].size) { return false; }
        map->ram_bytes += map->ram[i].size;
    }
    for (unsigned i = 0; i < map->reserved_count; ++i) {
        struct memory_range r = map->reserved[i].range;
        if (!r.size || r.base > UINT64_MAX - r.size) { return false; }
    }
    return true;
}
