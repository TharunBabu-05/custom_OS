#include "host_assert.h"
#include <stdlib.h>
#include <string.h>
#include "heap.h"
#include "kfile.h"
#include "mmu.h"
#include "user_vm.h"
#include <time.h>
#include "user_abi.h"
#include "page_swap.h"
#include "page_cache.h"

enum { PAGES = 1600, ROOT_INDEX = USER_MMAP_BASE >> 30 };
static unsigned char arena[PAGES * PAGE_SIZE + UOS_HUGE_PAGE_SIZE - 1];
static unsigned char (*ram)[PAGE_SIZE];
static bool claimed[PAGES], fail_read, fail_write, fail_sync, immutable_file;
static unsigned live, objects, pins, invalidations, writes, tlb_syncs;
static unsigned freed_runs;
static int allocation_budget = -1;
static unsigned char file[PAGE_SIZE + 7];
static uint32_t file_length = sizeof(file);
static void (*resize_mapping)(const void *, uint32_t);
static enum fs_result (*sync_mapping)(const void *, uint64_t, uint64_t, uint32_t);
static uint64_t root[512], child_root[512];

void *kmalloc(size_t bytes)
{
    void *p = calloc(1, bytes);
    if (p) { ++objects; }
    return p;
}
void *kcalloc(size_t count, size_t bytes)
{
    if (!count || !bytes || count > SIZE_MAX / bytes) { return NULL; }
    return kmalloc(count * bytes);
}
void *kvmalloc(size_t bytes) { return kmalloc(bytes); }
bool kfree(void *p)
{
    if (p) {
        free(p);
        --objects;
    }
    return true;
}
bool page_alloc(uint64_t *physical)
{
    if (!allocation_budget) { return false; }
    for (unsigned i = 0; i < PAGES; ++i) {
        if (claimed[i]) { continue; }
        if (allocation_budget > 0) { --allocation_budget; }
        claimed[i] = true;
        ++live;
        *physical = (uintptr_t)ram[i];
        return true;
    }
    return false;
}
bool page_alloc_user(uint64_t *physical) { return page_alloc(physical); }
unsigned page_zero(uint64_t physical)
{
    memset((void *)(uintptr_t)physical, 0, PAGE_SIZE);
    return 0;
}
bool page_frame_info(uint64_t physical, struct page_frame_info *out)
{
    bool inside = physical >= (uintptr_t)ram && physical - (uintptr_t)ram < PAGES * PAGE_SIZE;
    bool live = inside && claimed[(physical - (uintptr_t)ram) / PAGE_SIZE];
    *out = (struct page_frame_info){live, live ? PAGE_KIND_USER : PAGE_KIND_FREE, 0};
    return inside;
}
bool page_set_kind(uint64_t physical, unsigned count, enum page_kind kind, uint32_t owner)
{
    (void)owner;
    assert(kind == PAGE_KIND_TABLE || kind == PAGE_KIND_USER);
    for (unsigned i = 0; i < count; ++i) {
        uint64_t at = physical + (uint64_t)i * PAGE_SIZE;
        assert(at >= (uintptr_t)ram && at - (uintptr_t)ram < PAGES * PAGE_SIZE);
        assert(claimed[(at - (uintptr_t)ram) / PAGE_SIZE]);
    }
    return true;
}
bool page_free(uint64_t physical)
{
    assert(physical >= (uintptr_t)ram && physical - (uintptr_t)ram < PAGES * PAGE_SIZE);
    unsigned page = (unsigned)((physical - (uintptr_t)ram) / PAGE_SIZE);
    assert(claimed[page]);
    claimed[page] = false;
    --live;
    return true;
}
bool page_alloc_aligned(unsigned count, unsigned alignment, uint64_t *physical)
{
    if (allocation_budget >= 0 && (unsigned)allocation_budget < count) { return false; }
    for (unsigned i = 0; i + count <= PAGES; i += alignment) {
        unsigned j = 0;
        while (j < count && !claimed[i + j]) { ++j; }
        if (j != count) { continue; }
        for (j = 0; j < count; ++j) { claimed[i + j] = true; }
        live += count;
        if (allocation_budget >= 0) { allocation_budget -= (int)count; }
        *physical = (uintptr_t)ram[i];
        return true;
    }
    return false;
}
bool page_free_run(uint64_t physical, unsigned count)
{
    if (count > 1) { ++freed_runs; }
    for (unsigned i = 0; i < count; ++i) { assert(page_free(physical + (uint64_t)i * PAGE_SIZE)); }
    return true;
}
static unsigned char saved_page[PAGE_SIZE];
static bool saved, swap_io_error;
bool page_swap_available(void) { return !saved; }
bool page_swap_is_disk(unsigned slot) { return slot == 1; }
static uint64_t reclaim_free = 1u << 20;
struct page_reclaim_stats page_reclaim_stats(void) { return (struct page_reclaim_stats){.free = reclaim_free}; }
/* One slot of swap: the run store is never offered (task 535). */
bool page_swap_has_disk(void) { return false; }
unsigned page_swap_store_run(const uint64_t *physical, unsigned count)
{
    (void)physical;
    (void)count;
    return 0;
}
unsigned page_swap_store(const void *page)
{
    assert(!saved);
    memcpy(saved_page, page, PAGE_SIZE);
    saved = true;
    return 1;
}
bool page_swap_load(unsigned slot, void *page)
{
    assert(slot == 1 && saved);
    if (swap_io_error) { return false; }
    memcpy(page, saved_page, PAGE_SIZE);
    return true;
}
void page_swap_release(unsigned slot)
{
    assert(slot == 1 && saved);
    saved = false;
}
void mmu_invalidate_asid(uint16_t tag)
{
    assert(tag);
    ++invalidations;
}
void mmu_tlb_sync(void) { ++tlb_syncs; }
void mmu_clean_user_code(uint64_t physical) { assert(physical); }
void mmu_publish_user_code(void) {}
bool kfile_immutable_boot(uint64_t owner, uint64_t handle) { return immutable_file && owner == 1 && handle == 1; }
enum fs_result kfile_stat(uint64_t owner, uint64_t handle, struct kfile_status *info)
{
    if (!((owner == 1 && handle == 1) || (owner && handle == 2 && pins))) { return FS_BAD_HANDLE; }
    *info = (struct kfile_status){file_length, 0, KFILE_READ | KFILE_WRITE};
    return FS_OK;
}
enum fs_result kfile_pin_mapping(
    uint64_t owner, uint64_t handle, uint64_t recipient, unsigned access, uint64_t *pin, const void **identity)
{
    assert(owner == 1 && handle == 1 && recipient != owner && (access & KFILE_READ));
    ++pins;
    *pin = 2;
    *identity = file;
    return FS_OK;
}
enum fs_result kfile_close(uint64_t owner, uint64_t pin)
{
    assert(owner && pin == 2 && pins);
    --pins;
    return FS_OK;
}
enum fs_result kfile_pread(uint64_t owner, uint64_t pin, void *buffer, size_t count, uint64_t offset, size_t *got)
{
    assert(owner && pin == 2 && pins && offset + count <= sizeof(file));
    if (fail_read) { return FS_IO; }
    memcpy(buffer, file + offset, count);
    *got = count;
    return FS_OK;
}
static uint64_t cached_page;
static uint64_t cached_image;
bool page_cache_take_image(
    unsigned inode, uint64_t revision, uint64_t offset, const void *bytes, size_t count, uint64_t *physical)
{
    assert(inode == 7 && revision == 3 && offset == PAGE_SIZE);
    if (!cached_image || memcmp((const void *)(uintptr_t)cached_image, bytes, count)) { return false; }
    for (size_t i = count; i < PAGE_SIZE; ++i) {
        if (((const unsigned char *)(uintptr_t)cached_image)[i]) { return false; }
    }
    *physical = cached_image;
    cached_image = 0;
    return true;
}
bool kfile_take_mapping_page(uint64_t owner, uint64_t pin, uint64_t offset, uint64_t *physical)
{
    assert(owner && pin == 2 && pins);
    if (!cached_page || offset != PAGE_SIZE) { return false; }
    *physical = cached_page;
    cached_page = 0;
    return true;
}
enum fs_result kfile_write_mapping(uint64_t owner, uint64_t pin, const void *buffer, size_t count, uint64_t offset)
{
    assert(owner && pin == 2 && pins && offset + count <= sizeof(file));
    if (fail_write) { return FS_IO; }
    memcpy(file + offset, buffer, count);
    ++writes;
    return FS_OK;
}
void kfile_set_page_resize(void (*resize)(const void *, uint32_t)) { resize_mapping = resize; }
void kfile_set_page_sync(enum fs_result (*writeback)(const void *, uint64_t, uint64_t, uint32_t))
{ sync_mapping = writeback; }
enum fs_result kfile_sync_mapping(uint64_t owner, uint64_t pin)
{
    assert(owner && pin == 2 && pins);
    return fail_sync ? FS_IO : FS_OK;
}
void kfile_set_page_lookup(void *(*lookup)(const void *identity, uint64_t offset, bool *dirty)) { (void)lookup; }

static void sparse(void)
{
    struct user_vm_space vm = {0};
    const uint64_t size = 96ULL << 20, base = USER_MMAP_BASE;
    unsigned permissions = UOS_READ | UOS_WRITE;
    assert(
        user_vm_map(&vm, root, 0, size, permissions, UOS_MAP_PRIVATE | UOS_MAP_ANON, 1, 0, 0, true) == (int64_t)base);
    assert(user_vm_private_word(&vm, base, true) && !user_vm_private_word(&vm, base + size, false));
    assert(!user_vm_private_word(&vm, base + 1, true));
    assert(!live && !root[ROOT_INDEX] && user_vm_fault(&vm, root, 1, base, true, 2) == USER_VM_FAULT_DENIED);
    for (int budget = 0; budget < 3; ++budget) {
        allocation_budget = budget;
        assert(user_vm_fault(&vm, root, 1, base, true, 3) == USER_VM_FAULT_NO_PAGES && !live && !root[ROOT_INDEX]);
    }
    allocation_budget = -1;
    for (unsigned i = 0; i < 48; ++i) {
        uint64_t a = base + ((uint64_t)i << 21);
        assert(user_vm_fault(&vm, root, 1, a, true, 3) == USER_VM_FAULT_OK);
        assert(user_vm_fault(&vm, root, 1, a + PAGE_SIZE, false, 1) == USER_VM_FAULT_OK);
    }
    assert(vm.resident == 96 && vm.table_pages == 49 && live == 145 && root[ROOT_INDEX]);
    struct user_translation entry;
    assert(user_vm_lookup(&vm, base, &entry) && entry.kind == USER_PAGE_RW);
    assert((entry.descriptor & (3ULL << 53)) == (3ULL << 53));
    uint64_t previous = entry.physical, destination;
    *(unsigned char *)(uintptr_t)previous = 43;
    assert(!user_vm_protect(&vm, 1, base, PAGE_SIZE, 0) && !user_vm_lookup(&vm, base, &entry));
    assert(!user_vm_private_word(&vm, base, false));
    assert(page_alloc(&destination) && user_vm_move_page(&vm, 1, previous, destination));
    assert(!user_vm_lookup(&vm, base, &entry) && page_free(previous));
    assert(!user_vm_protect(&vm, 1, base, PAGE_SIZE, permissions) && user_vm_lookup(&vm, base, &entry));
    assert(entry.physical == destination && *(const unsigned char *)(uintptr_t)entry.physical == 43);
    assert(!user_vm_unmap(&vm, root, 1, base, 2 * PAGE_SIZE) && vm.table_pages == 48);
    assert(user_vm_unmap(&vm, root, 1, base, size) == UOS_ENOENT);
    assert(!user_vm_unmap(&vm, root, 1, base + 2 * PAGE_SIZE, size - 2 * PAGE_SIZE));
    assert(!live && !objects && !root[ROOT_INDEX] && !vm.table_pages && invalidations);
    puts(
        "PASS: sparse mappings with 48 leaves, quota and allocation rollback, protection splits and empty table reclamation.");
}

static void files(void)
{
    struct user_vm_space vm = {0}, child = {0};
    const uint64_t base = USER_MMAP_BASE, a = base, b = base + PAGE_SIZE, c = b + PAGE_SIZE;
    const unsigned rw = UOS_READ | UOS_WRITE;
    file[PAGE_SIZE] = 'a';
    assert(user_vm_map(&vm, root, a, 7, rw, UOS_MAP_SHARED, 1, 1, PAGE_SIZE, true) == (int64_t)a);
    assert(user_vm_map(&vm, root, b, 7, UOS_READ, UOS_MAP_SHARED, 1, 1, PAGE_SIZE, true) == (int64_t)b);
    assert(user_vm_map(&vm, root, c, 7, rw, UOS_MAP_PRIVATE, 1, 1, PAGE_SIZE, true) == (int64_t)c);
    assert(user_vm_map(&vm, root, c + PAGE_SIZE, 7, rw, UOS_MAP_SHARED, 1, 1, PAGE_SIZE, false) == UOS_EACCES);
    assert(pins == 3 && !live);
    struct shared_word first, alias_word;
    assert(user_vm_shared_word(&vm, a, true, &first) && first.object == file && first.offset == PAGE_SIZE);
    assert(
        user_vm_shared_word(&vm, b, false, &alias_word) && alias_word.object == first.object &&
        alias_word.offset == first.offset);
    assert(!user_vm_shared_word(&vm, b, true, &alias_word) && !user_vm_shared_word(&vm, c, false, &alias_word));
    assert(
        !user_vm_shared_word(&vm, a + 1, false, &alias_word) && !user_vm_shared_word(&vm, a + 4, false, &alias_word));
    assert(!live);
    fail_read = true;
    assert(user_vm_fault(&vm, root, 1, a, true, 3) == USER_VM_FAULT_DENIED);
    assert(pins == 3 && !live && !root[ROOT_INDEX]);
    assert(page_alloc(&cached_page));
    (void)page_zero(cached_page);
    memcpy((void *)(uintptr_t)cached_page, file + PAGE_SIZE, 7);
    uint64_t original = cached_page;
    allocation_budget = 0;
    assert(user_vm_fault(&vm, root, 1, a, true, 3) == USER_VM_FAULT_NO_PAGES && cached_page == original);
    allocation_budget = -1;
    assert(user_vm_fault(&vm, root, 1, a, true, 3) == USER_VM_FAULT_OK);
    assert(!cached_page);
    assert(user_vm_fault(&vm, root, 1, b, false, 1) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&vm, root, 1, c, false, 1) == USER_VM_FAULT_OK);
    fail_read = false;
    assert(!user_vm_discardable(&vm));
    struct user_translation shared, alias, private;
    assert(user_vm_lookup(&vm, a, &shared) && user_vm_lookup(&vm, b, &alias) && user_vm_lookup(&vm, c, &private));
    assert(shared.physical == original);
    assert(shared.physical == alias.physical && shared.physical == private.physical && private.kind == USER_PAGE_RO);
    assert(!user_vm_move_page(&vm, 1, shared.physical, 0));
    assert(
        user_vm_fault(&vm, root, 1, c, true, 0) == USER_VM_FAULT_OK && user_vm_lookup(&vm, c, &private) &&
        private.physical != shared.physical);
    char *page = (void *)(uintptr_t)shared.physical;
    page[0] = 's';
    page[7] = 'x';
    fail_write = true;
    assert(user_vm_unmap(&vm, root, 1, a, PAGE_SIZE) == UOS_ERROR && pins == 3 && user_vm_lookup(&vm, a, &shared));
    fail_write = false;
    unsigned before_sync = tlb_syncs;
    assert(!user_vm_sync(&vm, a, 7) && writes == 1 && file[PAGE_SIZE] == 's');
    assert(user_vm_discardable(&vm) && tlb_syncs == before_sync + 1);
    assert(user_vm_lookup(&vm, a, &shared) && shared.kind == USER_PAGE_RO);
    file_length = PAGE_SIZE;
    assert(resize_mapping);
    resize_mapping(file, file_length);
    assert(!user_vm_lookup(&vm, a, &shared));
    assert(!user_vm_protect(&vm, 1, a, PAGE_SIZE, rw) && !user_vm_lookup(&vm, a, &shared));
    assert(user_vm_fault(&vm, root, 1, a, false, 0) == USER_VM_FAULT_DENIED);
    file_length = sizeof(file);
    memset(file + PAGE_SIZE, 0, 7);
    assert(user_vm_fault(&vm, root, 1, a, false, 0) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, a, &shared) && !*(const char *)(uintptr_t)shared.physical);
    unsigned baseline = live;
    allocation_budget = 1;
    assert(!user_vm_clone(&child, child_root, &vm) && live == baseline && pins == 3 && !child_root[ROOT_INDEX]);
    allocation_budget = -1;
    assert(user_vm_clone(&child, child_root, &vm));
    const struct user_vm_space *spaces[] = {&vm, &child};
    assert(user_vm_owned_pages(spaces, 2) == 6);
    user_vm_cow_parent(&vm, 1);
    assert(!user_vm_move_page(&vm, 1, private.physical, 0));
    assert(
        user_vm_fault(&child, child_root, 2, c, true, 0) == USER_VM_FAULT_OK && user_vm_lookup(&child, c, &alias) &&
        alias.physical != private.physical);
    assert(user_vm_owned_pages(spaces, 2) == 7 && user_vm_owned_pages(spaces, 2) == 7);
    assert(user_vm_restrict(&vm, 1) && !user_vm_access(&vm, a, true));
    assert(user_vm_protect(&vm, 1, b, 7, rw) == UOS_EACCES);
    assert(!user_vm_shared_word(&vm, a, true, &alias_word));
    assert(!user_vm_protect(&vm, 1, b, 7, 0) && !user_vm_shared_word(&vm, b, false, &alias_word));
    assert(!user_vm_unmap(&child, child_root, 2, a, 3 * PAGE_SIZE) && !child_root[ROOT_INDEX]);
    fail_write = true;
    assert(!user_vm_unmap(&vm, root, 1, a, 3 * PAGE_SIZE) && !root[ROOT_INDEX]);
    assert(!live && !objects && !pins);
    assert(!user_vm_shared_word(&vm, a, false, &alias_word));
    puts(
        "PASS: file alias identity, private CoW across fork, failed writeback retains mapping, rights and pin cleanup.");
}

static unsigned shm_releases;
static void note_shm_release(const void *identity)
{
    (void)identity;
    ++shm_releases;
}

/* Task 578: shared memory objects share pages across mappings and fork,
 * never copy MAP_SHARED pages, copy MAP_PRIVATE ones, and free everything
 * once the last mapping and reference are gone. */
static void shared_objects(void)
{
    struct user_vm_space vm = {0}, child = {0};
    const unsigned rw = UOS_READ | UOS_WRITE;
    const uint64_t a = USER_MMAP_BASE, b = a + 4 * PAGE_SIZE, c = b + PAGE_SIZE;
    user_shm_set_release(note_shm_release);
    struct user_shm *shm = user_shm_create();
    assert(shm && !user_shm_resize(shm, 2 * PAGE_SIZE + 5) && user_shm_bytes(shm) == 2 * PAGE_SIZE + 5);
    assert(user_shm_resize(shm, USER_SHM_MAX_BYTES + 1) == UOS_ENOSPC);
    assert(user_vm_map_shm(&vm, root, a, 4 * PAGE_SIZE, rw, UOS_MAP_SHARED, shm, 0, true) == (int64_t)a);
    assert(user_vm_map_shm(&vm, root, b, PAGE_SIZE, rw, UOS_MAP_SHARED, shm, PAGE_SIZE, true) == (int64_t)b);
    assert(user_vm_map_shm(&vm, root, c, PAGE_SIZE, rw, UOS_MAP_PRIVATE, shm, PAGE_SIZE, true) == (int64_t)c);
    assert(user_vm_map_shm(&vm, root, 0, PAGE_SIZE, rw, UOS_MAP_SHARED, shm, 0, false) == UOS_EACCES);
    assert(user_vm_map_shm(&vm, root, 0, PAGE_SIZE, rw, UOS_MAP_SHARED, shm, 7, true) == UOS_ERROR);
    assert(user_vm_map_shm(&vm, root, 0, PAGE_SIZE, rw, UOS_MAP_SHARED | UOS_MAP_ANON, shm, 0, true) == UOS_ERROR);
    assert(user_shm_resize(shm, PAGE_SIZE) == UOS_EBUSY && user_shm_bytes(shm) == 2 * PAGE_SIZE + 5);
    assert(!live);
    assert(user_vm_fault(&vm, root, 1, a + PAGE_SIZE, true, 3) == USER_VM_FAULT_OK);
    const unsigned tables = live - 1; /* the middle table and one leaf */
    assert(user_vm_fault(&vm, root, 1, b, true, 3) == USER_VM_FAULT_OK && live == tables + 1);
    assert(user_vm_fault(&vm, root, 1, a + 2 * PAGE_SIZE, false, 3) == USER_VM_FAULT_OK && live == tables + 2);
    assert(user_vm_fault(&vm, root, 1, a + 3 * PAGE_SIZE, false, 3) == USER_VM_FAULT_DENIED);
    struct user_translation one, alias, copy;
    assert(user_vm_lookup(&vm, a + PAGE_SIZE, &one) && user_vm_lookup(&vm, b, &alias));
    assert(one.physical == alias.physical && one.kind == USER_PAGE_RW);
    *(char *)(uintptr_t)one.physical = 's';
    assert(user_vm_fault(&vm, root, 1, c, false, 3) == USER_VM_FAULT_OK && user_vm_lookup(&vm, c, &copy));
    assert(copy.physical == one.physical && copy.kind == USER_PAGE_RO);
    assert(user_vm_fault(&vm, root, 1, c, true, 3) == USER_VM_FAULT_OK && user_vm_lookup(&vm, c, &copy));
    assert(copy.physical != one.physical && *(const char *)(uintptr_t)copy.physical == 's' && live == tables + 3);
    struct shared_word word;
    assert(user_vm_shm_word(&vm, b, true, &word) && word.object == (const void *)shm && word.offset == PAGE_SIZE);
    assert(user_vm_shm_word(&vm, a + PAGE_SIZE + 4, false, &word) && word.offset == PAGE_SIZE + 4);
    assert(!user_vm_shm_word(&vm, c, false, &word) && !user_vm_shm_word(&vm, a + 2 * PAGE_SIZE + 4, false, &word));
    assert(user_vm_clone(&child, child_root, &vm));
    user_vm_cow_parent(&vm, 1);
    assert(user_vm_fault(&child, child_root, 2, b, true, 3) == USER_VM_FAULT_OK && user_vm_lookup(&child, b, &alias));
    assert(alias.physical == one.physical);
    *(char *)(uintptr_t)alias.physical = 'c';
    assert(user_vm_lookup(&vm, b, &one) && *(const char *)(uintptr_t)one.physical == 'c');
    assert(!user_vm_unmap(&child, child_root, 2, a, 6 * PAGE_SIZE) && !child_root[ROOT_INDEX]);
    assert(!user_vm_unmap(&vm, root, 1, a, 6 * PAGE_SIZE) && !root[ROOT_INDEX]);
    assert(live == 2 && !shm_releases); /* the object still holds its pages */
    assert(!user_shm_resize(shm, PAGE_SIZE) && !live && user_shm_bytes(shm) == PAGE_SIZE);
    assert(user_shm_put(shm) && !live && shm_releases == 1 && !objects);
    puts(
        "PASS: shared memory objects: one page per offset across mappings and fork, private copies, size bounds, "
        "EBUSY on shrinking while mapped, futex words keyed by the object, teardown frees every page.");
}

static void batched_writeback(void)
{
    fail_write = false;
    struct user_vm_space vm = {0};
    uint64_t base = USER_MMAP_BASE;
    unsigned rw = UOS_READ | UOS_WRITE;
    assert(user_vm_map(&vm, root, base, sizeof(file), rw, UOS_MAP_SHARED, 1, 1, 0, true) == (int64_t)base);
    assert(user_vm_fault(&vm, root, 1, base, true, 3) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&vm, root, 1, base + PAGE_SIZE, true, 1) == USER_VM_FAULT_OK);
    unsigned before = tlb_syncs;
    fail_sync = true;
    assert(user_vm_sync(&vm, base, sizeof(file)) < 0 && tlb_syncs == before);
    struct user_translation t;
    assert(user_vm_lookup(&vm, base, &t) && t.kind == USER_PAGE_RW);
    assert(user_vm_lookup(&vm, base + PAGE_SIZE, &t) && t.kind == USER_PAGE_RW);
    fail_sync = false;
    assert(!user_vm_sync(&vm, base, sizeof(file)) && tlb_syncs == before + 1);
    assert(user_vm_lookup(&vm, base, &t) && t.kind == USER_PAGE_RO);
    assert(user_vm_lookup(&vm, base + PAGE_SIZE, &t) && t.kind == USER_PAGE_RO);
    assert(!user_vm_sync(&vm, base, sizeof(file)) && tlb_syncs == before + 1);
    assert(user_vm_fault(&vm, root, 1, base, true, 0) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&vm, root, 1, base + PAGE_SIZE, true, 0) == USER_VM_FAULT_OK);
    assert(sync_mapping && sync_mapping(file, 1, 2, file_length) == FS_OK && tlb_syncs == before + 2);
    assert(user_vm_lookup(&vm, base, &t) && t.kind == USER_PAGE_RO);
    assert(user_vm_lookup(&vm, base + PAGE_SIZE, &t) && t.kind == USER_PAGE_RO);
    assert(!user_vm_unmap(&vm, root, 1, base, sizeof(file)) && !live && !objects && !pins);
    puts(
        "PASS: multi-page writeback synchronizes translations once after durable sync; failure retains dirty permissions.");
}

static void reclaim_cursor(void)
{
    struct user_vm_space vm = {0};
    uint64_t base = USER_MMAP_BASE, other = base + UOS_HUGE_PAGE_SIZE;
    assert(
        user_vm_map(
            &vm, root, base, UOS_HUGE_PAGE_SIZE + PAGE_SIZE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 1, 0,
            0, true) == (int64_t)base);
    assert(user_vm_fault(&vm, root, 1, base, true, 3) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&vm, root, 1, other, true, 2) == USER_VM_FAULT_OK);
    vm.reclaim_leaf = 0;
    vm.reclaim_offset = 1;
    assert(!user_vm_reclaim(&vm, 1, 0, true) && vm.resident == 2 && !saved);
    unsigned before = invalidations;
    user_vm_touch(&vm, 1, base + USER_MMAP_SIZE);
    assert(invalidations == before);
    assert(user_vm_reclaim(&vm, 1, base, false) && vm.resident == 1 && saved);
    assert(user_vm_restore_disk(&vm, 1) && !saved);
    assert(!user_vm_unmap(&vm, root, 1, base, UOS_HUGE_PAGE_SIZE + PAGE_SIZE) && !live && !objects);
    puts("PASS: wrapped reclaim visits each leaf once and rejects aliased out-of-range touches.");
}

static void blocks_and_reclaim(void)
{
    unsigned rw = UOS_READ | UOS_WRITE, anon = UOS_MAP_ANON | UOS_MAP_PRIVATE;
    struct user_vm_space vm = {0}, child = {0};
    uint64_t start = USER_MMAP_BASE;
    assert(user_vm_map(&vm, root, start, PAGE_SIZE, rw, anon, 1, 0, 0, false) == (int64_t)start);
    uint64_t base = start + UOS_HUGE_PAGE_SIZE;
    assert(user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon | UOS_MAP_HUGETLB, 1, 0, 0, false) == (int64_t)base);
    assert(user_vm_fault(&vm, root, 1, base, true, 512) == USER_VM_FAULT_DENIED);
    allocation_budget = 512;
    assert(user_vm_fault(&vm, root, 1, base, true, 513) == USER_VM_FAULT_NO_PAGES && !live);
    allocation_budget = -1;
    assert(
        user_vm_fault(&vm, root, 1, base, true, 513) == USER_VM_FAULT_OK && vm.resident == 512 && vm.table_pages == 1);
    struct user_translation t;
    assert(
        user_vm_lookup(&vm, base + UOS_HUGE_PAGE_SIZE - 1, &t) && (t.descriptor & 3) == 1 &&
        t.physical % UOS_HUGE_PAGE_SIZE == UOS_HUGE_PAGE_SIZE - 1);
    *(unsigned char *)(uintptr_t)t.physical = 91;
    assert(user_vm_protect(&vm, 1, base + PAGE_SIZE, PAGE_SIZE, 0) == UOS_ERROR);
    assert(!user_vm_protect(&vm, 1, base, UOS_HUGE_PAGE_SIZE, 0) && !user_vm_lookup(&vm, base, &t));
    assert(!user_vm_protect(&vm, 1, base, UOS_HUGE_PAGE_SIZE, rw));
    assert(user_vm_clone(&child, child_root, &vm));
    assert(user_vm_lookup(&child, base + UOS_HUGE_PAGE_SIZE - 1, &t) && *(unsigned char *)(uintptr_t)t.physical == 91);
    assert(user_vm_unmap(&vm, root, 1, base + PAGE_SIZE, PAGE_SIZE) == UOS_ERROR);
    assert(!user_vm_unmap(&child, child_root, 2, base, UOS_HUGE_PAGE_SIZE) && user_vm_destroy(&child, false));
    assert(!user_vm_unmap(&vm, root, 1, base, UOS_HUGE_PAGE_SIZE) && !live);

    assert(user_vm_fault(&vm, root, 1, start, true, 3) == USER_VM_FAULT_OK && user_vm_lookup(&vm, start, &t));
    *(unsigned char *)(uintptr_t)t.physical = 24;
    assert(!user_vm_reclaim(&vm, 1, 0, true));
    user_vm_touch(&vm, 1, start);
    assert(!user_vm_reclaim(&vm, 1, 0, false) && !user_vm_reclaim(&vm, 1, 0, true));
    assert(user_vm_reclaim(&vm, 1, 0, false) && !vm.resident && vm.swapped == 1 && !user_vm_lookup(&vm, start, &t));
    assert(user_vm_clone(&child, child_root, &vm));
    swap_io_error = true;
    assert(user_vm_fault(&child, child_root, 2, start, true, 0) == USER_VM_FAULT_DENIED && child.swapped == 1 && saved);
    swap_io_error = false;
    assert(user_vm_fault(&child, child_root, 2, start, true, 0) == USER_VM_FAULT_OK && saved);
    assert(user_vm_lookup(&child, start, &t) && *(unsigned char *)(uintptr_t)t.physical == 24);
    *(unsigned char *)(uintptr_t)t.physical = 33;
    assert(user_vm_restore_disk(&vm, 1) && !saved);
    assert(user_vm_lookup(&vm, start, &t) && *(unsigned char *)(uintptr_t)t.physical == 24);
    assert(!user_vm_unmap(&vm, root, 1, start, PAGE_SIZE));
    assert(!user_vm_unmap(&child, child_root, 2, start, PAGE_SIZE));
    assert(!live && !objects && !root[ROOT_INDEX] && !child_root[ROOT_INDEX]);
    puts("PASS: huge block alignment, fault rollback, protection, fork, eviction, failed page-in and disk drain.");
}

/* Transparent 2 MiB blocks (task 541): placement, block fault, fork copy,
 * split on partial munmap and mprotect with data kept, low-memory fallback. */
static void transparent_blocks(void)
{
    unsigned rw = UOS_READ | UOS_WRITE, anon = UOS_MAP_ANON | UOS_MAP_PRIVATE;
    struct user_vm_space vm = {0}, child = {0};
    struct user_translation t;
    user_vm_set_thp(true);
    struct user_vm_thp_stats before = user_vm_thp_stats();
    int64_t mapped = user_vm_map(&vm, root, 0, 2 * UOS_HUGE_PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(mapped > 0 && !(mapped % UOS_HUGE_PAGE_SIZE));
    uint64_t base = (uint64_t)mapped;
    assert(user_vm_fault(&vm, root, 1, base + 5 * PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, base, &t) && (t.descriptor & 3) == 1 && vm.resident == 512 && vm.table_pages == 1);
    assert(user_vm_thp_stats().blocks == before.blocks + 1);
    *(unsigned char *)(uintptr_t)t.physical = 7;
    *(unsigned char *)(uintptr_t)(t.physical + 300 * PAGE_SIZE) = 9;
    assert(user_vm_clone(&child, child_root, &vm));
    assert(!user_vm_unmap(&vm, root, 1, base + 256 * PAGE_SIZE, PAGE_SIZE));
    assert(user_vm_thp_stats().splits == before.splits + 1 && vm.resident == 511 && vm.table_pages == 2);
    assert(user_vm_lookup(&vm, base, &t) && (t.descriptor & 3) == 3 && *(unsigned char *)(uintptr_t)t.physical == 7);
    assert(!user_vm_lookup(&vm, base + 256 * PAGE_SIZE, &t));
    assert(user_vm_lookup(&vm, base + 300 * PAGE_SIZE, &t) && *(unsigned char *)(uintptr_t)t.physical == 9);
    assert(!user_vm_protect(&child, 2, base + PAGE_SIZE, PAGE_SIZE, UOS_READ));
    assert(user_vm_thp_stats().splits == before.splits + 2);
    assert(user_vm_lookup(&child, base + PAGE_SIZE, &t) && t.kind == USER_PAGE_RO);
    assert(user_vm_lookup(&child, base + 300 * PAGE_SIZE, &t) && t.kind == USER_PAGE_RW);
    assert(*(unsigned char *)(uintptr_t)t.physical == 9);
    reclaim_free = 0;
    assert(user_vm_fault(&vm, root, 1, base + UOS_HUGE_PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, base + UOS_HUGE_PAGE_SIZE, &t) && (t.descriptor & 3) == 3);
    assert(user_vm_thp_stats().fallbacks == before.fallbacks + 1);
    reclaim_free = 1u << 20;
    /* munmap refuses a range with a hole (it syncs first), so unmap around the page removed above. */
    unsigned runs = freed_runs;
    assert(!user_vm_unmap(&vm, root, 1, base, 256 * PAGE_SIZE));
    assert(freed_runs == runs + 1);
    assert(!user_vm_unmap(&vm, root, 1, base + 257 * PAGE_SIZE, 2 * UOS_HUGE_PAGE_SIZE - 257 * PAGE_SIZE));
    assert(!user_vm_unmap(&child, child_root, 2, base, 2 * UOS_HUGE_PAGE_SIZE) && user_vm_destroy(&child, false));
    user_vm_set_thp(false);
    assert(!live && !objects && !root[ROOT_INDEX] && !child_root[ROOT_INDEX]);
    puts(
        "PASS: transparent 2 MiB blocks: aligned placement, block fault, fork copy, split on partial munmap and "
        "mprotect with data kept, low-memory fallback to 4 KiB pages.");
}

/* A new 2 MiB block is zeroed 128 KiB per fault: the access is retried
 * (PARTIAL) until the block is whole and mapped, so no single fault zeroes
 * 2 MiB. A transparent fault elsewhere takes a page meanwhile, an explicit
 * huge area waits its turn, and unmap and teardown free a pending block. */
static void transparent_zeroing_steps(void)
{
    unsigned rw = UOS_READ | UOS_WRITE, anon = UOS_MAP_ANON | UOS_MAP_PRIVATE;
    const unsigned steps = UOS_HUGE_PAGE_SIZE / (128 * 1024);
    struct user_vm_space vm = {0};
    struct user_translation t;
    user_vm_set_thp(true);
    for (unsigned i = 0; i < PAGES; ++i) {
        if (!claimed[i]) { memset(ram[i], 0xa5, PAGE_SIZE); }
    }
    struct user_vm_thp_stats before = user_vm_thp_stats();
    int64_t mapped = user_vm_map(&vm, root, 0, 3 * UOS_HUGE_PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(mapped > 0 && !(mapped % UOS_HUGE_PAGE_SIZE));
    uint64_t base = (uint64_t)mapped;
    enum user_vm_fault_result result;
    unsigned partial = 0;
    while ((result = user_vm_fault_accounted(&vm, root, 1, base + 5 * PAGE_SIZE, true, 1024)) ==
           USER_VM_FAULT_PARTIAL) {
        ++partial;
        assert(!user_vm_lookup(&vm, base, &t) && vm.pending && vm.resident == 512);
    }
    assert(result == USER_VM_FAULT_OK && partial == steps - 1 && !vm.pending && vm.resident == 512);
    assert(user_vm_lookup(&vm, base, &t) && (t.descriptor & 3) == 1);
    for (uint64_t offset = 0; offset < UOS_HUGE_PAGE_SIZE; offset += sizeof(uint64_t)) {
        assert(!*(const uint64_t *)(uintptr_t)(t.physical + offset));
    }
    assert(user_vm_thp_stats().blocks == before.blocks + 1);
    /* Slot 1 starts a block; a fault in slot 2 meanwhile maps one page. */
    assert(user_vm_fault_accounted(&vm, root, 1, base + UOS_HUGE_PAGE_SIZE, true, 1024) == USER_VM_FAULT_PARTIAL);
    assert(user_vm_fault_accounted(&vm, root, 1, base + 2 * UOS_HUGE_PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, base + 2 * UOS_HUGE_PAGE_SIZE, &t) && (t.descriptor & 3) == 3);
    assert(user_vm_thp_stats().fallbacks == before.fallbacks && vm.pending && vm.resident == 1025);
    /* Unmapping the slot frees its pending block. */
    assert(!user_vm_unmap(&vm, root, 1, base + UOS_HUGE_PAGE_SIZE, UOS_HUGE_PAGE_SIZE));
    assert(!vm.pending && vm.resident == 513);
    /* An explicit huge area waits for a transparent block pending elsewhere,
     * then zeroes its own; user_vm_fault() retries to the end. */
    int64_t huge = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon | UOS_MAP_HUGETLB, 1, 0, 0, false);
    assert(huge > 0 && !(huge % UOS_HUGE_PAGE_SIZE));
    /* The arena holds three aligned blocks: give the first region back. */
    assert(!user_vm_unmap(&vm, root, 1, base, UOS_HUGE_PAGE_SIZE));
    assert(!user_vm_unmap(&vm, root, 1, base + 2 * UOS_HUGE_PAGE_SIZE, UOS_HUGE_PAGE_SIZE) && !vm.resident);
    int64_t other = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(other > 0);
    assert(user_vm_fault_accounted(&vm, root, 1, (uint64_t)other, true, 2048) == USER_VM_FAULT_PARTIAL);
    partial = 0;
    while ((result = user_vm_fault_accounted(&vm, root, 1, (uint64_t)huge, true, 2048)) == USER_VM_FAULT_PARTIAL) {
        ++partial;
    }
    assert(result == USER_VM_FAULT_OK && partial == 2 * steps - 2 && !vm.pending);
    assert(user_vm_lookup(&vm, (uint64_t)other, &t) && (t.descriptor & 3) == 1);
    assert(user_vm_lookup(&vm, (uint64_t)huge, &t) && (t.descriptor & 3) == 1);
    assert(!user_vm_unmap(&vm, root, 1, (uint64_t)other, UOS_HUGE_PAGE_SIZE));
    assert(!user_vm_unmap(&vm, root, 1, (uint64_t)huge, UOS_HUGE_PAGE_SIZE) && !vm.resident);
    /* Teardown frees a block that is still being zeroed. */
    int64_t last = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(last > 0);
    assert(user_vm_fault_accounted(&vm, root, 1, (uint64_t)last, true, 2048) == USER_VM_FAULT_PARTIAL && vm.pending);
    assert(user_vm_destroy(&vm, false));
    root[ROOT_INDEX] = 0; /* the process root table goes with the process */
    user_vm_set_thp(false);
    assert(!live && !objects);
    puts(
        "PASS: transparent 2 MiB blocks zero 128 KiB per fault and map when whole; another slot takes a page "
        "meanwhile, a huge area waits its turn, and unmap and teardown free a pending block.");
}

static void transparent_unmap_boundaries(void)
{
    struct user_vm_space vm = {0};
    struct user_translation left, right, check;
    uint64_t length = 2 * UOS_HUGE_PAGE_SIZE;
    user_vm_set_thp(true);
    int64_t mapped =
        user_vm_map(&vm, root, 0, length, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 1, 0, 0, false);
    assert(mapped > 0);
    uint64_t base = (uint64_t)mapped, last = base + length - PAGE_SIZE;
    assert(user_vm_fault(&vm, root, 1, base, true, 2048) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&vm, root, 1, last, true, 2048) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, base, &left) && (left.descriptor & 3) == 1);
    assert(user_vm_lookup(&vm, last, &right) && (right.descriptor & 3) == 1);
    memset((void *)(uintptr_t)left.physical, 7, UOS_HUGE_PAGE_SIZE);
    memset((void *)(uintptr_t)(right.physical + PAGE_SIZE - UOS_HUGE_PAGE_SIZE), 9, UOS_HUGE_PAGE_SIZE);
    unsigned before = live, before_objects = objects;
    allocation_budget = 1;
    assert(user_vm_unmap(&vm, root, 1, base + PAGE_SIZE, length - 2 * PAGE_SIZE) == UOS_ENOMEM);
    allocation_budget = -1;
    assert(live == before && objects == before_objects && vm.resident == 1024);
    assert(user_vm_lookup(&vm, base, &check) && check.descriptor == left.descriptor);
    assert(user_vm_lookup(&vm, last, &check) && check.descriptor == right.descriptor);
    unsigned runs = freed_runs;
    assert(!user_vm_unmap(&vm, root, 1, base + PAGE_SIZE, length - 2 * PAGE_SIZE));
    assert(freed_runs == runs + 2 && vm.resident == 2 && vm.table_pages == 3);
    assert(user_vm_lookup(&vm, base, &check) && check.physical == left.physical && (check.descriptor & 3) == 3);
    assert(user_vm_lookup(&vm, last, &check) && check.physical == right.physical && (check.descriptor & 3) == 3);
    assert(*(const unsigned char *)(uintptr_t)left.physical == 7);
    assert(*(const unsigned char *)(uintptr_t)right.physical == 9);
    assert(!*(const unsigned char *)(uintptr_t)(left.physical + PAGE_SIZE));
    assert(!*(const unsigned char *)(uintptr_t)(right.physical - PAGE_SIZE));
    assert(!user_vm_lookup(&vm, base + PAGE_SIZE, &check) && !user_vm_lookup(&vm, last - PAGE_SIZE, &check));
    assert(!user_vm_unmap(&vm, root, 1, base, PAGE_SIZE) && !user_vm_unmap(&vm, root, 1, last, PAGE_SIZE));
    mapped = user_vm_map(
        &vm, root, 0, UOS_HUGE_PAGE_SIZE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 1, 0, 0, false);
    assert(mapped > 0);
    base = (uint64_t)mapped;
    last = base + UOS_HUGE_PAGE_SIZE - PAGE_SIZE;
    assert(user_vm_fault_accounted(&vm, root, 1, base, true, 1024) == USER_VM_FAULT_PARTIAL && vm.pending);
    assert(!user_vm_unmap(&vm, root, 1, last, PAGE_SIZE) && !vm.pending && !vm.resident);
    assert(user_vm_fault(&vm, root, 1, base, true, 1024) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&vm, base, &check) && (check.descriptor & 3) == 3);
    assert(!user_vm_lookup(&vm, last, &check));
    assert(!user_vm_unmap(&vm, root, 1, base, UOS_HUGE_PAGE_SIZE - PAGE_SIZE));
    user_vm_set_thp(false);
    assert(!live && !objects && !root[ROOT_INDEX]);
    puts("PASS: partial unmap kept both huge-page boundaries on allocation failure and freed both runs on success.");
}

/* THP on by default (task 567): an idle collapse turns 512 private pages
 * into one block with the data kept; a hole, a shared page or a partial
 * area refuses; fork and reclaim split a transparent block back into pages. */
static void transparent_collapse(void)
{
    unsigned rw = UOS_READ | UOS_WRITE, anon = UOS_MAP_ANON | UOS_MAP_PRIVATE;
    struct user_vm_space vm = {0}, child = {0};
    struct user_translation t;
    assert(user_vm_thp_stats().enabled);
    user_vm_set_thp(false);
    int64_t mapped = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(mapped > 0 && !(mapped % UOS_HUGE_PAGE_SIZE));
    uint64_t base = (uint64_t)mapped;
    for (unsigned i = 0; i < 511; ++i) {
        assert(user_vm_fault(&vm, root, 1, base + i * PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
        assert(user_vm_lookup(&vm, base + i * PAGE_SIZE, &t));
        *(unsigned *)(uintptr_t)t.physical = i + 1;
    }
    struct user_vm_thp_stats before = user_vm_thp_stats();
    assert(!user_vm_collapse(&vm, 1, 4)); /* policy off */
    user_vm_set_thp(true);
    assert(!user_vm_collapse(&vm, 1, 4)); /* one page missing */
    assert(user_vm_fault(&vm, root, 1, base + 511 * PAGE_SIZE, false, 1024) == USER_VM_FAULT_OK);
    assert(user_vm_clone(&child, child_root, &vm));
    assert(!user_vm_collapse(&vm, 1, 4)); /* shared with the child */
    assert(!user_vm_unmap(&child, child_root, 2, base, UOS_HUGE_PAGE_SIZE) && user_vm_destroy(&child, false));
    reclaim_free = 0;
    assert(!user_vm_collapse(&vm, 1, 4)); /* low memory */
    reclaim_free = 1u << 20;
    unsigned resident = vm.resident, tables = vm.table_pages, pages = live;
    assert(resident == 512 && tables == 2);
    assert(user_vm_collapse(&vm, 1, 4) == 1 && user_vm_thp_stats().collapses == before.collapses + 1);
    assert(vm.resident == 512 && vm.table_pages == 1 && live == pages - 1);
    assert(user_vm_lookup(&vm, base, &t) && (t.descriptor & 3) == 1 && t.kind == USER_PAGE_RW);
    for (unsigned i = 0; i < 511; ++i) { assert(((unsigned *)(uintptr_t)t.physical)[i * PAGE_SIZE / 4] == i + 1); }
    assert(!user_vm_collapse(&vm, 1, 4)); /* nothing left to collapse */
    /* Fork splits the block first so the child shares pages copy-on-write. */
    uint64_t splits = user_vm_thp_stats().splits;
    assert(user_vm_split_transparent(&vm, 1) && user_vm_thp_stats().splits == splits + 1 && vm.table_pages == 2);
    assert(user_vm_lookup(&vm, base + 7 * PAGE_SIZE, &t) && (t.descriptor & 3) == 3);
    assert(*(unsigned *)(uintptr_t)t.physical == 8);
    assert(user_vm_collapse(&vm, 1, 4) == 1);
    /* Reclaim cannot swap a block: it splits one, then ages and swaps a page. */
    uint64_t reclaim_splits = user_vm_thp_stats().reclaim_splits;
    assert(!user_vm_reclaim(&vm, 1, 0, false) && user_vm_thp_stats().reclaim_splits == reclaim_splits + 1);
    assert(!vm.blocks && vm.leaves && vm.resident == 512);
    assert(!user_vm_reclaim(&vm, 1, 0, true));
    assert(user_vm_reclaim(&vm, 1, 0, false) && vm.resident == 511 && vm.swapped == 1 && saved);
    assert(!user_vm_collapse(&vm, 1, 4)); /* a swapped page refuses */
    assert(!user_vm_unmap(&vm, root, 1, base, UOS_HUGE_PAGE_SIZE));
    assert(!saved && !live && !objects && !root[ROOT_INDEX] && !child_root[ROOT_INDEX]);
    /* UOS_MAP_NOHUGE: 4 KiB faults with the policy on, and no collapse. */
    mapped = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon | UOS_MAP_NOHUGE, 1, 0, 0, false);
    assert(mapped > 0);
    for (unsigned i = 0; i < UOS_HUGE_PAGE_SIZE / PAGE_SIZE; ++i) {
        assert(user_vm_fault(&vm, root, 1, (uint64_t)mapped + i * PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
    }
    assert(user_vm_lookup(&vm, (uint64_t)mapped, &t) && (t.descriptor & 3) == 3 && !vm.blocks);
    assert(!user_vm_collapse(&vm, 1, 4));
    assert(
        user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE, rw, anon | UOS_MAP_NOHUGE | UOS_MAP_HUGETLB, 1, 0, 0, false) < 0);
    assert(!user_vm_unmap(&vm, root, 1, (uint64_t)mapped, UOS_HUGE_PAGE_SIZE));
    assert(!live && !objects && !root[ROOT_INDEX]);
    /* An area that covers only part of the slot never collapses. */
    user_vm_set_thp(false);
    mapped = user_vm_map(&vm, root, 0, UOS_HUGE_PAGE_SIZE - PAGE_SIZE, rw, anon, 1, 0, 0, false);
    assert(mapped > 0);
    for (unsigned i = 0; i < 511; ++i) {
        assert(user_vm_fault(&vm, root, 1, (uint64_t)mapped + i * PAGE_SIZE, true, 1024) == USER_VM_FAULT_OK);
    }
    user_vm_set_thp(true);
    assert(!user_vm_collapse(&vm, 1, 4));
    assert(!user_vm_unmap(&vm, root, 1, (uint64_t)mapped, UOS_HUGE_PAGE_SIZE - PAGE_SIZE));
    assert(!live && !objects && !root[ROOT_INDEX]);
    puts(
        "PASS: THP default on: idle collapse keeps data and refuses holes, shared, swapped, partial and low-memory "
        "slots; fork and reclaim split blocks into pages.");
}

static void immutable_image_pages(void)
{
    struct user_vm_space execute = {0}, mapping = {0};
    uint64_t address = USER_MMAP_BASE;
    struct app_segment segment = {
        .vaddr = address, .filesz = PAGE_SIZE, .memsz = PAGE_SIZE, .flags = APP_PF_R | APP_PF_X};
    immutable_file = true;
    assert(user_vm_load_segment(&execute, root, &segment, file, true));
    assert(
        user_vm_map(&mapping, child_root, address, PAGE_SIZE, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE, 1, 1, 0, false) ==
        (int64_t)address);
    assert(user_vm_fault(&execute, root, 1, address, false, 3) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&mapping, child_root, 2, address, false, 3) == USER_VM_FAULT_OK);
    struct user_translation code, data;
    unsigned references;
    assert(user_vm_lookup(&execute, address, &code) && user_vm_lookup(&mapping, address, &data));
    assert(code.physical == data.physical && user_vm_image_shared(&references) == 1 && references == 2);
    struct app_segment alias = segment;
    alias.vaddr += PAGE_SIZE;
    assert(user_vm_load_segment(&mapping, child_root, &alias, file, true));
    allocation_budget = 0;
    assert(user_vm_fault(&mapping, child_root, 2, alias.vaddr, false, 1) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&mapping, alias.vaddr, &data) && code.physical == data.physical);
    allocation_budget = -1;
    /* The file and the shorter segment agree on their prefix. The shorter
     * segment must still have a zero tail before it can share a page. */
    const unsigned char shorter[] = {'x', 'y'};
    alias.vaddr += PAGE_SIZE;
    alias.filesz = 1;
    assert(user_vm_load_segment(&mapping, child_root, &alias, shorter, true));
    alias.vaddr += PAGE_SIZE;
    alias.filesz = 2;
    assert(user_vm_load_segment(&mapping, child_root, &alias, shorter, true));
    assert(user_vm_fault(&mapping, child_root, 2, alias.vaddr, false, 1) == USER_VM_FAULT_OK);
    assert(user_vm_fault(&mapping, child_root, 2, alias.vaddr - PAGE_SIZE, false, 1) == USER_VM_FAULT_OK);
    struct user_translation full, tail;
    assert(user_vm_lookup(&mapping, alias.vaddr, &full));
    assert(user_vm_lookup(&mapping, alias.vaddr - PAGE_SIZE, &tail) && full.physical != tail.physical);
    assert(((const unsigned char *)(uintptr_t)tail.physical)[1] == 0);
    assert(user_vm_fault(&mapping, child_root, 2, address, true, 0) == USER_VM_FAULT_OK);
    assert(user_vm_lookup(&mapping, address, &data) && data.physical != code.physical);
    *(unsigned char *)(uintptr_t)data.physical ^= 0xff;
    assert(*(unsigned char *)(uintptr_t)code.physical == file[0]);
    assert(!user_vm_unmap(&mapping, child_root, 2, address, 4 * PAGE_SIZE));
    assert(user_vm_destroy(&execute, false) && user_vm_destroy(&mapping, false));
    assert(!live && !objects && !pins);
    root[ROOT_INDEX] = 0;
    immutable_file = false;
    puts("PASS: ELF faults reuse cache frames without allocation, preserve zero tails and isolate private writes.");
}

static void storage_image_pages(void)
{
    struct user_vm_space vm = {0};
    uint64_t base = USER_MMAP_BASE;
    struct app_segment segment = {
        .vaddr = base, .offset = PAGE_SIZE, .filesz = 7, .memsz = PAGE_SIZE, .flags = APP_PF_R | APP_PF_X};
    assert(page_alloc(&cached_image));
    (void)page_zero(cached_image);
    memcpy((void *)(uintptr_t)cached_image, file + PAGE_SIZE, 7);
    uint64_t expected = cached_image;
    assert(user_vm_load_cached_segment(&vm, root, &segment, file, true, 7, 3));
    /* Build the tables first on another VMA. A donated cache frame then
     * satisfies the executable fault without allocating user memory. */
    assert(
        user_vm_map(
            &vm, root, base + 2 * PAGE_SIZE, PAGE_SIZE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0, 0,
            false) > 0);
    assert(user_vm_fault(&vm, root, 1, base + 2 * PAGE_SIZE, true, 3) == USER_VM_FAULT_OK);
    allocation_budget = 0;
    assert(user_vm_fault(&vm, root, 1, base, false, 1) == USER_VM_FAULT_OK);
    struct user_translation code;
    assert(!cached_image && user_vm_lookup(&vm, base, &code) && code.physical == expected);
    allocation_budget = -1;
    assert(user_vm_destroy(&vm, false));
    root[ROOT_INDEX] = 0;
    assert(!live && !objects);

    assert(page_alloc(&cached_image));
    (void)page_zero(cached_image);
    memcpy((void *)(uintptr_t)cached_image, file + PAGE_SIZE, 7);
    ((unsigned char *)(uintptr_t)cached_image)[7] = 1;
    expected = cached_image;
    assert(user_vm_load_cached_segment(&vm, root, &segment, file, true, 7, 3));
    assert(user_vm_fault(&vm, root, 1, base, false, 3) == USER_VM_FAULT_OK);
    assert(cached_image == expected && user_vm_lookup(&vm, base, &code) && code.physical != expected);
    assert(!memcmp((const void *)(uintptr_t)code.physical, file + PAGE_SIZE, 7));
    assert(!((const unsigned char *)(uintptr_t)code.physical)[7]);
    assert(page_free(cached_image));
    cached_image = 0;
    assert(user_vm_destroy(&vm, false) && !live && !objects);
    root[ROOT_INDEX] = 0;
    puts("PASS: ELF uses an existing authenticated storage frame and refuses a nonzero segment tail.");
}

/* Task 539: 10,000 mappings with randomized placement through the AVL
 * index. Lookups must match a page model, and lookup cost must stay flat
 * as the number of areas grows. */
static uint64_t lcg_state = 0x9e3779b97f4a7c15ULL;
static uint64_t lcg(void)
{
    lcg_state = lcg_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return lcg_state >> 17;
}
static double lookup_ns(const struct user_vm_space *vm)
{
    enum { PROBES = 2000000 };
    unsigned hits = 0;
    clock_t start = clock();
    for (unsigned i = 0; i < PROBES; ++i) {
        hits += user_vm_access(vm, USER_MMAP_BASE + (lcg() % (USER_MMAP_SIZE / PAGE_SIZE)) * PAGE_SIZE, false);
    }
    clock_t end = clock();
    assert(hits <= PROBES);
    return (double)(end - start) * 1e9 / CLOCKS_PER_SEC / PROBES;
}
static void many_regions(void)
{
    enum { PAGES = USER_MMAP_SIZE / PAGE_SIZE, TARGET = 10000 };
    static unsigned char model[PAGES];
    struct user_vm_space vm = {0};
    const unsigned rw = UOS_READ | UOS_WRITE, flags = UOS_MAP_PRIVATE | UOS_MAP_ANON;
    unsigned created = 0;
    double small = 0;
    while (created < TARGET) {
        uint64_t page = lcg() % (PAGES - 4), count = 1 + lcg() % 3;
        int64_t r =
            user_vm_map(&vm, root, USER_MMAP_BASE + page * PAGE_SIZE, count * PAGE_SIZE, rw, flags, 1, 0, 0, true);
        bool free_run = true;
        for (uint64_t i = 0; i < count; ++i) { free_run &= !model[page + i]; }
        assert(free_run ? r == (int64_t)(USER_MMAP_BASE + page * PAGE_SIZE) : r == UOS_EEXIST);
        if (r < 0) { continue; }
        for (uint64_t i = 0; i < count; ++i) { model[page + i] = 1; }
        if (++created == 100) { small = lookup_ns(&vm); }
    }
    double large = lookup_ns(&vm);
    for (unsigned i = 0; i < 20000; ++i) {
        uint64_t page = lcg() % PAGES;
        assert(user_vm_access(&vm, USER_MMAP_BASE + page * PAGE_SIZE, false) == (model[page] != 0));
    }
    /* Unmap random single pages: whole areas go, larger ones split. */
    for (unsigned i = 0; i < 4000; ++i) {
        uint64_t page = lcg() % PAGES;
        if (!model[page]) { continue; }
        assert(!user_vm_unmap(&vm, root, 1, USER_MMAP_BASE + page * PAGE_SIZE, PAGE_SIZE));
        model[page] = 0;
    }
    for (unsigned i = 0; i < 20000; ++i) {
        uint64_t page = lcg() % PAGES;
        assert(user_vm_access(&vm, USER_MMAP_BASE + page * PAGE_SIZE, false) == (model[page] != 0));
    }
    assert(user_vm_destroy(&vm, false) && !vm.index && !vm.areas);
    /* 100x the areas may cost a few more tree levels, never 100x. */
    assert(large < small * 4 + 50);
    printf(
        "PASS: 10000 randomly placed mappings, 4000 unmaps and splits; lookup %.0f ns at 100 areas, %.0f ns at "
        "10000.\n",
        small, large);
}

int main(void)
{
    uintptr_t base = ((uintptr_t)arena + UOS_HUGE_PAGE_SIZE - 1) & ~(UOS_HUGE_PAGE_SIZE - 1);
    ram = (void *)base;
    transparent_collapse();
    transparent_unmap_boundaries();
    user_vm_set_thp(false); /* the older cases count 4 KiB pages */
    sparse();
    files();
    shared_objects();
    batched_writeback();
    reclaim_cursor();
    immutable_image_pages();
    storage_image_pages();
    blocks_and_reclaim();
    transparent_blocks();
    transparent_zeroing_steps();
    many_regions();
    return 0;
}
