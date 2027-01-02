#include "user_vm.h"
#include "arch.h"
#include "fault_inject.h"
#include "user_abi.h"
#include "heap.h"
#include "kfile.h"
#include "mmu.h"
#include "page_swap.h"
#include "page_cache.h"
#include "sha256.h"
#include "crypto.h"
#include <string.h>

enum { ROOT_SLOT = USER_MMAP_BASE >> 30, LEAF_PAGES = 512, VM_EXEC = UOS_PROT_EXEC, JIT_MAX_PAGES = 16 };
struct mapped_file {
    uint64_t owner, pin;
    const void *identity;
    unsigned bytes, refs;
    bool immutable;
};
struct elf_backing {
    struct elf_backing *next;
    unsigned refs;
    size_t bytes;
    unsigned inode;
    uint64_t revision, file_offset;
    bool share;
    unsigned char data[];
};
/* A shared memory object (task 578): zero-filled pages shared by every
 * mapping. The object holds one reference on each page it has handed out;
 * MAP_SHARED areas never copy on write, MAP_PRIVATE ones copy as usual. */
struct user_shm {
    unsigned refs, mappings, capacity;
    uint64_t bytes;
    struct vm_page **page;
};
struct user_vma {
    struct user_vma *next, *left, *right; /* sorted list, and AVL index by first */
    int height;
    struct mapped_file *file;
    struct user_shm *shm;
    struct elf_backing *image;
    uint64_t first, end, offset;
    unsigned protection, ceiling;
    bool shared, huge, elf, jit, nohuge;
};
struct vm_page {
    struct vm_page *next;
    const void *identity;
    uint64_t offset, physical;
    unsigned refs, swap;
    bool dirty, counted, image;
};
struct user_vm_leaf {
    struct user_vm_leaf *next, *cache_next;
    uint64_t *entries;
    uint64_t split_physical;
    unsigned index, used;
    struct vm_page *pages[LEAF_PAGES];
};
struct user_vm_block {
    struct user_vm_block *next;
    uint64_t physical;
    unsigned index;
    bool transparent; /* an automatic block inside an ordinary anonymous area */
};
/* Transparent large pages (task 541): with the policy on, the first fault in
 * a 2 MiB slot that an ordinary private anonymous read-write area covers
 * whole, with nothing mapped there yet, maps one 2 MiB block. That saves
 * the L3 table and 511 faults. Partial munmap or mprotect splits a block
 * into individual pages for the addresses that stay mapped. */
/* On by default (task 567): reclaim and fork split blocks back into pages,
 * and an idle-time pass collapses fully populated slots into blocks. */
static bool thp_enabled = true;
static uint64_t thp_blocks, thp_splits, thp_fallbacks, thp_collapses, thp_reclaim_splits;
static bool split_block(struct user_vm_space *, uint16_t, struct user_vm_block *);
static struct vm_page *file_pages, *image_pages;
static struct user_vm_leaf *cache_leaves;
enum { DIRTY_FILE_PAGE_LIMIT = 32 };
static unsigned dirty_file_pages;
static struct user_vma *area_at(const struct user_vm_space *, uint64_t);
static struct user_vm_block *block_at(const struct user_vm_space *, unsigned);
static uint64_t leaf_base(const struct user_vm_leaf *);

static bool io_pinned(const struct user_vm_space *vm, uint64_t first, uint64_t end)
{
    for (const struct user_vm_io_pins *pin = vm->io_pins; pin; pin = pin->next) {
        for (unsigned i = 0; i < pin->count; ++i) {
            if (pin->pages[i] >= first && pin->pages[i] < end) { return true; }
        }
    }
    return false;
}

void user_vm_usage(const struct user_vm_space *vm, struct user_vm_usage *usage)
{
    usage->resident += vm->resident;
    usage->swapped += vm->swapped;
    for (const struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            const struct vm_page *page = leaf->pages[i];
            if (!page || page->swap) { continue; }
            const struct user_vma *area = area_at(vm, leaf_base(leaf) + i * PAGE_SIZE);
            usage->shared += page->refs > 1 || (area && area->shared);
            usage->dirty += page->dirty;
        }
    }
}

/* EL0 slices are quiescent during brokered VM changes. Downgrade every
 * writable alias before reusing its dirty budget so the next store faults. */
static void clean_file_page(struct vm_page *page)
{
    for (struct user_vm_leaf *leaf = cache_leaves; leaf; leaf = leaf->cache_next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            if (leaf->pages[i] == page && leaf->entries[i]) {
                leaf->entries[i] = arch_user_pte_readonly(leaf->entries[i]);
            }
        }
    }
    page->dirty = false;
    --dirty_file_pages;
}
static void resize_file_pages(const void *identity, uint32_t length)
{
    bool changed = false;
    for (struct vm_page *page = file_pages; page; page = page->next) {
        if (page->identity != identity || page->offset + PAGE_SIZE <= length) { continue; }
        size_t keep = page->offset < length ? length - page->offset : 0;
        memset((unsigned char *)(uintptr_t)page->physical + keep, 0, PAGE_SIZE - keep);
        if (keep) { continue; }
        if (page->dirty) {
            page->dirty = false;
            --dirty_file_pages;
        }
        for (struct user_vm_leaf *leaf = cache_leaves; leaf; leaf = leaf->cache_next) {
            for (unsigned slot = 0; slot < LEAF_PAGES; ++slot) {
                if (leaf->pages[slot] == page && leaf->entries[slot]) {
                    leaf->entries[slot] = 0;
                    changed = true;
                }
            }
        }
    }
    if (changed) { mmu_tlb_sync(); }
}
static uint32_t current_file_bytes(const struct mapped_file *file)
{
    struct kfile_status status;
    return kfile_stat(file->owner, file->pin, &status) == FS_OK ? status.bytes : file->bytes;
}
static void *lookup_file_page(const void *identity, uint64_t offset, bool *dirty)
{
    for (struct vm_page *page = file_pages; page; page = page->next) {
        if (page->identity == identity && page->offset == offset) {
            *dirty = page->dirty;
            return (void *)(uintptr_t)page->physical;
        }
    }
    return NULL;
}

static enum fs_result sync_file_pages(const void *identity, uint64_t owner, uint64_t pin, uint32_t length)
{
    for (struct vm_page *page = file_pages; page; page = page->next) {
        if (page->identity != identity || !page->dirty || page->offset >= length) { continue; }
        size_t bytes = length - page->offset;
        if (bytes > PAGE_SIZE) { bytes = PAGE_SIZE; }
        enum fs_result result =
            kfile_write_mapping(owner, pin, (const void *)(uintptr_t)page->physical, bytes, page->offset);
        if (result != FS_OK) { return result; }
    }
    enum fs_result result = kfile_sync_mapping(owner, pin);
    if (result != FS_OK) { return result; }
    bool cleaned = false;
    for (struct vm_page *page = file_pages; page; page = page->next) {
        if (page->identity == identity && page->dirty && page->offset < length) {
            clean_file_page(page);
            cleaned = true;
        }
    }
    if (cleaned) { mmu_tlb_sync(); }
    return FS_OK;
}
static struct elf_backing *image_backings;
static struct vm_page *share_image_page(struct vm_page *);

void user_vm_ranges(const struct user_vm_space *vm, user_vm_emit_range emit, void *context)
{
    for (const struct user_vma *area = vm->areas; area; area = area->next) {
        emit(area->first, area->end, area->protection, area->shared, context);
    }
}

static bool rounded(uint64_t bytes, uint64_t *length)
{
    if (!bytes || bytes > USER_MMAP_SIZE) { return false; }
    *length = (bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return true;
}

static bool extent(uint64_t first, uint64_t bytes, uint64_t *end)
{
    uint64_t length;
    if (!user_mmap_address(first) || first % PAGE_SIZE || !rounded(bytes, &length) ||
        length > USER_MMAP_BASE + USER_MMAP_SIZE - first) {
        return false;
    }
    *end = first + length;
    return true;
}

static bool rights(uint64_t protection)
{ return !protection || protection == UOS_READ || protection == (UOS_READ | UOS_WRITE); }

/* Areas never overlap, so their start addresses are unique AVL keys. The
 * sorted list stays for ordered walks; lookups take O(log n) (task 539). */
static int index_height(const struct user_vma *n) { return n ? n->height : 0; }
static void index_fix(struct user_vma *n)
{
    int l = index_height(n->left), r = index_height(n->right);
    n->height = 1 + (l > r ? l : r);
}
static struct user_vma *index_rotate(struct user_vma *n, bool left)
{
    struct user_vma *child = left ? n->right : n->left;
    if (left) {
        n->right = child->left;
        child->left = n;
    } else {
        n->left = child->right;
        child->right = n;
    }
    index_fix(n);
    index_fix(child);
    return child;
}
static struct user_vma *index_balance(struct user_vma *n)
{
    index_fix(n);
    int skew = index_height(n->left) - index_height(n->right);
    if (skew > 1) {
        if (index_height(n->left->left) < index_height(n->left->right)) { n->left = index_rotate(n->left, true); }
        return index_rotate(n, false);
    }
    if (skew < -1) {
        if (index_height(n->right->right) < index_height(n->right->left)) { n->right = index_rotate(n->right, false); }
        return index_rotate(n, true);
    }
    return n;
}
static struct user_vma *index_insert(struct user_vma *root, struct user_vma *area)
{
    if (!root) {
        area->left = area->right = NULL;
        area->height = 1;
        return area;
    }
    if (area->first < root->first) {
        root->left = index_insert(root->left, area);
    } else {
        root->right = index_insert(root->right, area);
    }
    return index_balance(root);
}
static struct user_vma *index_take_min(struct user_vma *root, struct user_vma **minimum)
{
    if (!root->left) {
        *minimum = root;
        return root->right;
    }
    root->left = index_take_min(root->left, minimum);
    return index_balance(root);
}
static struct user_vma *index_remove(struct user_vma *root, const struct user_vma *area)
{
    if (!root) { return NULL; }
    if (area->first < root->first) {
        root->left = index_remove(root->left, area);
    } else if (area->first > root->first) {
        root->right = index_remove(root->right, area);
    } else {
        if (!root->left || !root->right) { return root->left ? root->left : root->right; }
        struct user_vma *successor;
        struct user_vma *rest = index_take_min(root->right, &successor);
        successor->left = root->left;
        successor->right = rest;
        root = successor;
    }
    return index_balance(root);
}

static struct user_vma *area_at(const struct user_vm_space *vm, uint64_t address)
{
    struct user_vma *floor = NULL;
    for (struct user_vma *n = vm->index; n;) {
        if (n->first <= address) {
            floor = n;
            n = n->right;
        } else {
            n = n->left;
        }
    }
    return floor && address < floor->end ? floor : NULL;
}

static struct user_vm_leaf *leaf_at(const struct user_vm_space *vm, unsigned index)
{
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        if (leaf->index == index) { return leaf; }
    }
    return NULL;
}

static uint64_t leaf_base(const struct user_vm_leaf *leaf)
{ return USER_MMAP_BASE + (uint64_t)leaf->index * LEAF_PAGES * PAGE_SIZE; }

static unsigned leaf_slot(uint64_t address) { return (address >> 21) & 511; }
static unsigned page_slot(uint64_t address) { return (address >> 12) & 511; }

static uint64_t *table_page(void)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return NULL; }
    (void)page_set_kind(physical, 1, PAGE_KIND_TABLE, 0);
    (void)page_zero(physical);
    return (void *)(uintptr_t)physical;
}

static bool release_table(uint64_t *table) { return !table || page_free((uintptr_t)table); }

bool user_vm_install(const struct user_vm_space *vm, uint64_t root[512])
{
    if (!vm->middle) { return true; }
    if (root[ROOT_SLOT]) { return false; }
    root[ROOT_SLOT] = arch_user_pte_table((uintptr_t)vm->middle);
    return true;
}

bool user_vm_access(const struct user_vm_space *vm, uint64_t address, bool write)
{
    const struct user_vma *area = area_at(vm, address);
    return area && (area->protection & (write ? UOS_WRITE : UOS_READ));
}

bool user_vm_shared_word(const struct user_vm_space *vm, uint64_t address, bool write, struct shared_word *word)
{
    if (address % sizeof(uint32_t)) { return false; }
    const struct user_vma *area = area_at(vm, address);
    if (!area || !area->shared || !(area->protection & (write ? UOS_WRITE : UOS_READ))) { return false; }
    uint64_t offset = area->offset + address - area->first;
    uint64_t size = area->shm ? area->shm->bytes : current_file_bytes(area->file);
    if (offset > size || size - offset < sizeof(uint32_t)) { return false; }
    *word = (struct shared_word){area->shm ? (const void *)area->shm : area->file->identity, offset};
    return true;
}

bool user_vm_shm_word(const struct user_vm_space *vm, uint64_t address, bool write, struct shared_word *word)
{
    const struct user_vma *area = area_at(vm, address);
    return area && area->shm && user_vm_shared_word(vm, address, write, word);
}

bool user_vm_private_word(const struct user_vm_space *vm, uint64_t address, bool write)
{
    if (address % sizeof(uint32_t)) { return false; }
    const struct user_vma *area = area_at(vm, address);
    return area && !area->shared && (area->protection & (write ? UOS_WRITE : UOS_READ));
}

bool user_vm_lookup(const struct user_vm_space *vm, uint64_t address, struct user_translation *out)
{
    if (!user_mmap_address(address)) { return false; }
    uint64_t middle = vm->middle ? vm->middle[leaf_slot(address)] : 0;
    if (arch_user_pte_is_block(middle)) {
        *out = (struct user_translation){
            arch_user_pte_physical(middle) | (address & (UOS_HUGE_PAGE_SIZE - 1)), middle,
            arch_user_pte_writable(middle) ? USER_PAGE_RW : USER_PAGE_RO};
        return true;
    }
    const struct user_vm_leaf *leaf = leaf_at(vm, leaf_slot(address));
    uint64_t entry = leaf ? leaf->entries[page_slot(address)] : 0;
    if (!arch_user_pte_valid(entry)) { return false; }
    enum user_page_kind kind = arch_user_pte_executable(entry) ? USER_PAGE_RX
        : arch_user_pte_writable(entry)                        ? USER_PAGE_RW
                                                               : USER_PAGE_RO;
    *out = (struct user_translation){arch_user_pte_physical(entry) | (address & (PAGE_SIZE - 1)), entry, kind};
    return true;
}

bool user_vm_new_anon_page(const struct user_vm_space *vm, uint64_t address, bool write)
{
    const struct user_vma *area = area_at(vm, address);
    if (!area || area->file || area->elf || area->shared || area->huge ||
        !(area->protection & (write ? UOS_WRITE : UOS_READ))) {
        return false;
    }
    if (block_at(vm, leaf_slot(address))) { return false; }
    const struct user_vm_leaf *leaf = leaf_at(vm, leaf_slot(address));
    return !leaf || !leaf->pages[page_slot(address)];
}

static int64_t file_error(enum fs_result result)
{
    switch (result) {
        case FS_BAD_HANDLE: return UOS_EBADF;
        case FS_ACCESS: return UOS_EACCES;
        case FS_NO_HANDLES:
        case FS_NO_SPACE:
        case FS_NO_NODES: return UOS_ENOSPC;
        case FS_NO_MEMORY: return UOS_ENOMEM;
        case FS_READ_ONLY: return UOS_EROFS;
        case FS_BUSY: return UOS_EBUSY;
        default: return UOS_ERROR;
    }
}

/* Find room for length bytes at address (or anywhere, when zero). */
static int64_t place(
    struct user_vm_space *vm, uint64_t *address, uint64_t bytes, uint64_t length, uint64_t alignment,
    struct user_vma ***out, uint64_t *end)
{
    const uint64_t limit = USER_MMAP_BASE + USER_MMAP_SIZE;
    struct user_vma **link = &vm->areas;
    if (*address) {
        if (!extent(*address, bytes, end)) { return UOS_ERROR; }
        while (*link && (*link)->end <= *address) { link = &(*link)->next; }
        if (*link && (*link)->first < *end) { return UOS_EEXIST; }
    } else {
        uint64_t at = USER_MMAP_BASE;
        while (*link && ((*link)->first < at || length > (*link)->first - at)) {
            if ((*link)->end > at) { at = ((*link)->end + alignment - 1) & ~(alignment - 1); }
            link = &(*link)->next;
        }
        if (length > limit - at) { return UOS_ENOSPC; }
        *address = at;
        *end = at + length;
    }
    *out = link;
    return 0;
}

int64_t user_vm_map(
    struct user_vm_space *vm, uint64_t *root, uint64_t address, uint64_t bytes, uint64_t protection, uint64_t flags,
    uint64_t owner, uint64_t handle, uint64_t offset, bool allow_write)
{
    uint64_t length, end;
    bool anon = (flags & UOS_MAP_ANON) != 0, shared = (flags & UOS_MAP_SHARED) != 0,
         huge = (flags & UOS_MAP_HUGETLB) != 0;
    bool jit = (flags & UOS_MAP_JIT) != 0, nohuge = (flags & UOS_MAP_NOHUGE) != 0;
    uint64_t alignment = huge ? UOS_HUGE_PAGE_SIZE : PAGE_SIZE;
    if (thp_enabled && anon && !shared && !jit && !nohuge && bytes >= UOS_HUGE_PAGE_SIZE) {
        alignment = UOS_HUGE_PAGE_SIZE;
    }
    if (!rights(protection) || !rounded(bytes, &length) || (nohuge && huge) ||
        (flags & ~(uint64_t)(UOS_MAP_ANON | UOS_MAP_HUGETLB | UOS_MAP_JIT | UOS_MAP_NOHUGE)) !=
            (shared ? UOS_MAP_SHARED : UOS_MAP_PRIVATE) ||
        (jit &&
         (!anon || shared || huge || protection != (UOS_READ | UOS_WRITE) || length > JIT_MAX_PAGES * PAGE_SIZE)) ||
        (huge && (!anon || bytes % alignment || address % alignment)) ||
        (anon ? handle || offset || shared : !handle || offset % PAGE_SIZE) ||
        (root[ROOT_SLOT] != (vm->middle ? arch_user_pte_table((uintptr_t)vm->middle) : 0))) {
        return UOS_ERROR;
    }
    struct user_vma **link;
    int64_t placed = place(vm, &address, bytes, length, alignment, &link, &end);
    if (placed) { return placed; }
    struct user_vma *area = kmalloc(sizeof(*area));
    if (!area) { return UOS_ENOMEM; }
    unsigned ceiling = UOS_READ | UOS_WRITE;
    struct mapped_file *backing = NULL;
    if (!anon) {
        struct kfile_status status;
        enum fs_result result = kfile_stat(owner, handle, &status);
        if (result != FS_OK) {
            (void)kfree(area);
            return file_error(result);
        }
        if (offset >= status.bytes || bytes > status.bytes - offset) {
            (void)kfree(area);
            return UOS_ERROR;
        }
        bool immutable = kfile_immutable_boot(owner, handle);
        if (shared && (immutable || !(status.flags & KFILE_WRITE) || !allow_write)) { ceiling = UOS_READ; }
        if (!(status.flags & KFILE_READ) || (protection & ~(uint64_t)ceiling)) {
            (void)kfree(area);
            return UOS_EACCES;
        }
        backing = kmalloc(sizeof(*backing));
        if (!backing) {
            (void)kfree(area);
            return UOS_ENOMEM;
        }
        *backing = (struct mapped_file){
            .owner = (owner | (1ULL << 62)), .bytes = status.bytes, .refs = 1, .immutable = immutable};
        unsigned access = shared && (ceiling & UOS_WRITE) ? KFILE_READ | KFILE_WRITE : KFILE_READ;
        result = kfile_pin_mapping(owner, handle, backing->owner, access, &backing->pin, &backing->identity);
        if (result != FS_OK) {
            (void)kfree(backing);
            (void)kfree(area);
            return file_error(result);
        }
        kfile_set_page_lookup(lookup_file_page);
        kfile_set_page_sync(sync_file_pages);
        kfile_set_page_resize(resize_file_pages);
    }
    *area = (struct user_vma){
        .next = *link,
        .file = backing,
        .first = address,
        .end = end,
        .offset = offset,
        .protection = (unsigned)protection,
        .ceiling = ceiling,
        .shared = shared,
        .huge = huge,
        .jit = jit,
        .nohuge = nohuge};
    *link = area;
    vm->index = index_insert(vm->index, area);
    return (int64_t)address;
}

static bool put_page(struct vm_page *page)
{
    if (--page->refs) { return true; }
    if (page->swap) {
        page_swap_release(page->swap);
        return kfree(page);
    }
    if (page->identity || page->image) {
        struct vm_page **link = page->image ? &image_pages : &file_pages;
        while (*link != page) { link = &(*link)->next; }
        *link = page->next;
        if (page->dirty) { --dirty_file_pages; }
    }
    (void)page_zero(page->physical);
    bool clean = page_free(page->physical);
    return kfree(page) && clean;
}

static struct vm_page *new_page(enum user_vm_fault_result *result)
{
    struct vm_page *page = kmalloc(sizeof(*page));
    if (!page) {
        *result = USER_VM_FAULT_NO_PAGES;
        return NULL;
    }
    uint64_t physical;
    if (!page_alloc_user(&physical)) {
        *result = USER_VM_FAULT_NO_PAGES;
        (void)kfree(page);
        return NULL;
    }
    (void)page_set_kind(physical, 1, PAGE_KIND_USER, 0);
    (void)page_zero(physical);
    *page = (struct vm_page){.physical = physical, .refs = 1};
    return page;
}

static struct vm_page *find_image_page(const unsigned char *data, size_t bytes)
{
    for (struct vm_page *page = image_pages; page; page = page->next) {
        const unsigned char *resident = (const void *)(uintptr_t)page->physical;
        size_t matched = 0;
        while (matched < bytes && resident[matched] == data[matched]) { ++matched; }
        if (matched != bytes) { continue; }
        size_t tail = bytes;
        while (tail < PAGE_SIZE && !resident[tail]) { ++tail; }
        if (tail == PAGE_SIZE) {
            ++page->refs;
            return page;
        }
    }
    return NULL;
}

static void cache_image_page(struct vm_page *page)
{
    page->image = true;
    page->next = image_pages;
    image_pages = page;
}

static struct vm_page *read_image_page(const struct user_vma *area, uint64_t address, enum user_vm_fault_result *result)
{
    const struct elf_backing *image = area->image;
    uint64_t offset = area->offset + (address & ~(PAGE_SIZE - 1)) - area->first;
    size_t bytes = offset < image->bytes ? image->bytes - offset : 0;
    if (bytes > PAGE_SIZE) { bytes = PAGE_SIZE; }
    const unsigned char *data = bytes ? image->data + offset : NULL;
    bool share = image->share && !(area->protection & UOS_WRITE);
    if (share) {
        /* Match the authenticated image bytes and the zero tail before
         * allocating a frame for this fault. */
        struct vm_page *cached = find_image_page(data, bytes);
        if (cached) { return cached; }
        if (image->inode && bytes) {
            struct vm_page *donated = kmalloc(sizeof(*donated));
            uint64_t physical;
            if (donated &&
                page_cache_take_image(
                    image->inode, image->revision, image->file_offset + offset, data, bytes, &physical)) {
                *donated = (struct vm_page){.physical = physical, .refs = 1};
                cache_image_page(donated);
                return donated;
            }
            if (donated) { (void)kfree(donated); }
        }
    }
    struct vm_page *page = new_page(result);
    if (!page) { return NULL; }
    if (bytes) { memcpy((void *)(uintptr_t)page->physical, data, bytes); }
    if (share) { cache_image_page(page); }
    return page;
}

static size_t file_bytes(const struct mapped_file *file, uint64_t offset)
{
    uint32_t length = current_file_bytes(file);
    uint64_t remaining = offset < length ? length - offset : 0;
    return remaining < PAGE_SIZE ? (size_t)remaining : PAGE_SIZE;
}

static struct vm_page *shm_page(const struct user_vma *area, uint64_t address, enum user_vm_fault_result *result)
{
    struct user_shm *shm = area->shm;
    uint64_t index = (area->offset + address - area->first) / PAGE_SIZE;
    struct vm_page *page = shm->page[index];
    if (!page) {
        if (!(page = new_page(result))) { return NULL; }
        shm->page[index] = page; /* the object's reference */
    }
    ++page->refs;
    return page;
}

static struct vm_page *read_page(const struct user_vma *area, uint64_t address, enum user_vm_fault_result *result)
{
    if (area->shm) { return shm_page(area, address, result); }
    if (area->image) { return read_image_page(area, address, result); }
    if (!area->file) { return new_page(result); }
    struct mapped_file *file = area->file;
    uint64_t offset = area->offset + address - area->first;
    for (struct vm_page *p = file_pages; p; p = p->next) {
        if (p->identity == file->identity && p->offset == offset) {
            ++p->refs;
            return p;
        }
    }
    struct vm_page *page = new_page(result);
    if (!page) { return NULL; }
    uint64_t physical;
    if (kfile_take_mapping_page(file->owner, file->pin, offset, &physical)) {
        /* Obtain a user frame first so reserve limits and allocation fault injection
         * apply equally to cached and uncached faults. */
        (void)page_free(page->physical);
        page->physical = physical;
    } else {
        size_t bytes = file_bytes(file, offset), got;
        if (kfile_pread(file->owner, file->pin, (void *)(uintptr_t)page->physical, bytes, offset, &got) != FS_OK ||
            got != bytes) {
            (void)put_page(page);
            return NULL;
        }
    }
    if (file->immutable) { return share_image_page(page); }
    page->identity = file->identity;
    page->offset = offset;
    page->next = file_pages;
    file_pages = page;
    return page;
}

static uint64_t descriptor(const struct vm_page *page, unsigned protection)
{
    if (!protection || page->swap) { return 0; }
    return arch_user_pte_map(page->physical, protection & UOS_WRITE, protection & VM_EXEC, false);
}

static uint64_t block_descriptor(uint64_t physical, unsigned protection)
{ return protection ? arch_user_pte_map(physical, protection & UOS_WRITE, protection & VM_EXEC, true) : 0; }

static struct user_vm_block *block_at(const struct user_vm_space *vm, unsigned index)
{
    for (struct user_vm_block *block = vm->blocks; block; block = block->next) {
        if (block->index == index) { return block; }
    }
    return NULL;
}

static struct user_vm_block *allocate_block(unsigned index)
{
    struct user_vm_block *block = kmalloc(sizeof(*block));
    if (!block) { return NULL; }
    if (fault_inject(FAULT_USER_PAGE) || !page_alloc_aligned(LEAF_PAGES, LEAF_PAGES, &block->physical)) {
        (void)kfree(block);
        return NULL;
    }
    (void)page_set_kind(block->physical, LEAF_PAGES, PAGE_KIND_USER, 0);
    block->index = index;
    return block;
}

static bool release_block(struct user_vm_block *block)
{
    memset((void *)(uintptr_t)block->physical, 0, UOS_HUGE_PAGE_SIZE);
    bool clean = page_free_run(block->physical, LEAF_PAGES);
    return kfree(block) && clean;
}

static void attach_block(struct user_vm_space *vm, struct user_vm_block *block, unsigned protection)
{
    block->next = vm->blocks;
    vm->blocks = block;
    vm->middle[block->index] = block_descriptor(block->physical, protection);
    vm->resident += LEAF_PAGES;
}

/* A new 2 MiB block is zeroed ZERO_STEP bytes per fault: the faulting access
 * restarts (USER_VM_FAULT_PARTIAL) until the block is whole, so no single
 * exception spends the whole 2 MiB (the warm kernel latency budget). The
 * pending block is charged to the space but not mapped. */
enum { ZERO_STEP = 128 * 1024 };
_Static_assert(UOS_HUGE_PAGE_SIZE % ZERO_STEP == 0, "a block zeroes in whole steps");

static uint64_t block_base(const struct user_vm_block *block);

/* Give back a block that was never mapped: nothing was written to it but
 * zeros, so it needs no wipe. */
static bool discard_pending(struct user_vm_space *vm)
{
    struct user_vm_block *block = vm->pending;
    if (!block) { return true; }
    vm->pending = NULL;
    vm->pending_bytes = 0;
    vm->resident -= LEAF_PAGES;
    bool clean = page_free_run(block->physical, LEAF_PAGES);
    return kfree(block) && clean;
}

static enum user_vm_fault_result fault_block(
    struct user_vm_space *vm, uint64_t *root, uint16_t asid, unsigned index, unsigned protection, unsigned available,
    bool transparent)
{
    struct user_vm_block *block = block_at(vm, index);
    if (block) {
        vm->middle[index] = 0;
        if (asid) { mmu_invalidate_asid(asid); }
        vm->middle[index] = block_descriptor(block->physical, protection);
        if (asid) { mmu_invalidate_asid(asid); }
        return USER_VM_FAULT_OK;
    }
    block = vm->pending;
    if (!block) {
        if (available < LEAF_PAGES + !vm->middle) { return USER_VM_FAULT_QUOTA; }
        uint64_t *middle = vm->middle ? vm->middle : table_page();
        if (!middle) { return USER_VM_FAULT_NO_PAGES; }
        block = allocate_block(index);
        if (!block) {
            if (!vm->middle) { (void)release_table(middle); }
            return USER_VM_FAULT_NO_PAGES;
        }
        if (!vm->middle) {
            vm->middle = middle;
            root[ROOT_SLOT] = arch_user_pte_table((uintptr_t)middle);
            ++vm->table_pages;
        }
        block->transparent = transparent;
        vm->pending = block;
        vm->pending_bytes = 0;
        vm->resident += LEAF_PAGES;
    }
    /* A fault for another slot advances the pending block: each fault makes
     * progress, and the other slot is served once it is mapped. */
    memset((unsigned char *)(uintptr_t)block->physical + vm->pending_bytes, 0, ZERO_STEP);
    vm->pending_bytes += ZERO_STEP;
    if (vm->pending_bytes < UOS_HUGE_PAGE_SIZE) { return USER_VM_FAULT_PARTIAL; }
    const struct user_vma *owner = area_at(vm, block_base(block));
    vm->pending = NULL;
    vm->pending_bytes = 0;
    vm->resident -= LEAF_PAGES; /* attach_block charges it again */
    attach_block(vm, block, owner ? owner->protection : protection);
    if (block->transparent) { ++thp_blocks; }
    if (asid) { mmu_invalidate_asid(asid); }
    return block->index == index ? USER_VM_FAULT_OK : USER_VM_FAULT_PARTIAL;
}

static uint64_t slot_base(unsigned index) { return USER_MMAP_BASE + (uint64_t)index * UOS_HUGE_PAGE_SIZE; }

/* Low memory counts as a fallback: the fault maps a single page instead. */
static bool thp_candidate(const struct user_vm_space *vm, const struct user_vma *area, unsigned index)
{
    if (!thp_enabled || area->file || area->elf || area->image || area->shared || area->jit || area->nohuge ||
        area->protection != (UOS_READ | UOS_WRITE) || slot_base(index) < area->first ||
        area->end - slot_base(index) < UOS_HUGE_PAGE_SIZE || leaf_at(vm, index) || block_at(vm, index) ||
        io_pinned(vm, slot_base(index), slot_base(index) + UOS_HUGE_PAGE_SIZE)) {
        return false;
    }
    struct page_reclaim_stats memory = page_reclaim_stats();
    if (memory.free >= memory.high + LEAF_PAGES) { return true; }
    ++thp_fallbacks;
    return false;
}

static struct user_vm_leaf *new_leaf(unsigned index, enum user_vm_fault_result *result)
{
    struct user_vm_leaf *leaf = kmalloc(sizeof(*leaf));
    if (!leaf) {
        if (result) { *result = USER_VM_FAULT_NO_PAGES; }
        return NULL;
    }
    leaf->entries = table_page();
    if (!leaf->entries) {
        if (result) { *result = USER_VM_FAULT_NO_PAGES; }
        (void)kfree(leaf);
        return NULL;
    }
    leaf->index = index;
    leaf->cache_next = cache_leaves;
    cache_leaves = leaf;
    return leaf;
}

static bool free_leaf(struct user_vm_leaf *leaf)
{
    struct user_vm_leaf **link = &cache_leaves;
    while (*link != leaf) { link = &(*link)->cache_next; }
    *link = leaf->cache_next;
    bool clean = release_table(leaf->entries);
    return kfree(leaf) && clean;
}

enum user_vm_fault_result user_vm_fault_accounted(
    struct user_vm_space *vm, uint64_t *root, uint16_t asid, uint64_t address, bool write, unsigned available)
{
    const struct user_vma *area = area_at(vm, address);
    if (!area || !(area->protection & (write ? UOS_WRITE : UOS_READ))) { return USER_VM_FAULT_DENIED; }
    unsigned index = leaf_slot(address), slot = page_slot(address);
    if (area->huge) { return fault_block(vm, root, asid, index, area->protection, available, false); }
    /* A transparent block being zeroed continues; while one is pending for
     * another slot, this slot takes pages instead of waiting. */
    bool continuing = vm->pending && vm->pending->index == index;
    if (continuing || (!vm->pending && thp_candidate(vm, area, index))) {
        enum user_vm_fault_result made = fault_block(vm, root, asid, index, area->protection, available, true);
        if (made == USER_VM_FAULT_OK || made == USER_VM_FAULT_PARTIAL) { return made; }
        ++thp_fallbacks;
    }
    if (area->file && area->offset + (address & ~(PAGE_SIZE - 1)) - area->first >= current_file_bytes(area->file)) {
        return USER_VM_FAULT_DENIED;
    }
    if (area->shm && area->offset + (address & ~(PAGE_SIZE - 1)) - area->first >= area->shm->bytes) {
        return USER_VM_FAULT_DENIED;
    }
    struct user_vm_leaf *leaf = leaf_at(vm, index), *fresh = NULL;
    struct vm_page *old = leaf ? leaf->pages[slot] : NULL;
    uint64_t *middle = vm->middle;
    if (!old && available < 1u + !leaf + !middle) { return USER_VM_FAULT_QUOTA; }
    if (!middle && !(middle = table_page())) { return USER_VM_FAULT_NO_PAGES; }
    enum user_vm_fault_result result = USER_VM_FAULT_DENIED;
    if (!leaf && !(leaf = fresh = new_leaf(index, &result))) { goto fail; }
    struct vm_page *page = old ? old : read_page(area, address, &result);
    if (!page) { goto fail; }
    if (!old && (area->protection & VM_EXEC)) { mmu_clean_user_code(page->physical); }
    bool from_swap = page->swap != 0;
    if (from_swap) {
        page = new_page(&result);
        if (!page) { goto fail; }
        if (!page_swap_load(old->swap, (void *)(uintptr_t)page->physical)) {
            (void)put_page(page);
            goto fail;
        }
    } else if (write && !area->shared && (page->identity || page->image || page->refs > 1)) {
        struct vm_page *private = new_page(&result);
        if (!private) {
            if (!old) { (void)put_page(page); }
            goto fail;
        }
        memcpy((void *)(uintptr_t)private->physical, (const void *)(uintptr_t)page->physical, PAGE_SIZE);
        if (!old) { (void)put_page(page); }
        page = private;
    }
    if (write && area->shared && area->file && !page->dirty) {
        if (dirty_file_pages == DIRTY_FILE_PAGE_LIMIT) {
            const struct mapped_file *file = area->file;
            enum fs_result flushed = sync_file_pages(file->identity, file->owner, file->pin, current_file_bytes(file));
            if (flushed != FS_OK || dirty_file_pages == DIRTY_FILE_PAGE_LIMIT) {
                if (!old) { (void)put_page(page); }
                result = USER_VM_FAULT_DENIED;
                goto fail;
            }
        }
        page->dirty = true;
        ++dirty_file_pages;
    }
    /* Change a valid descriptor via break-before-make before releasing
     * any old backing. Every slice of this ASID is already quiescent. */
    if (leaf->entries[slot]) {
        leaf->entries[slot] = 0;
        if (asid) { mmu_invalidate_asid(asid); }
    }
    leaf->entries[slot] = descriptor(page, write ? UOS_READ | UOS_WRITE : area->protection & (UOS_READ | VM_EXEC));
    leaf->pages[slot] = page;
    if (!old) {
        ++vm->resident;
        ++leaf->used;
    } else if (from_swap) {
        ++vm->resident;
        --vm->swapped;
    }
    if (fresh) {
        leaf->next = vm->leaves;
        vm->leaves = leaf;
        middle[index] = arch_user_pte_table((uintptr_t)leaf->entries);
        ++vm->table_pages;
    }
    if (!vm->middle) {
        vm->middle = middle;
        root[ROOT_SLOT] = arch_user_pte_table((uintptr_t)middle);
        ++vm->table_pages;
    }
    if (asid) { mmu_invalidate_asid(asid); }
    if (!old && (area->protection & VM_EXEC)) { mmu_publish_user_code(); }
    return !old || old == page || put_page(old) ? USER_VM_FAULT_OK : USER_VM_FAULT_DENIED;
fail:
    if (fresh) { (void)free_leaf(fresh); }
    if (middle != vm->middle) { (void)release_table(middle); }
    return result;
}

enum user_vm_fault_result
user_vm_fault(struct user_vm_space *vm, uint64_t *root, uint16_t asid, uint64_t address, bool write, unsigned available)
{
    enum user_vm_fault_result result;
    do {
        result = user_vm_fault_accounted(vm, root, asid, address, write, available);
    } while (result == USER_VM_FAULT_PARTIAL);
    return result == USER_VM_FAULT_QUOTA ? USER_VM_FAULT_DENIED : result;
}

void user_vm_touch(struct user_vm_space *vm, uint16_t asid, uint64_t address)
{
    if (!user_mmap_address(address)) { return; }
    struct user_vm_leaf *leaf = leaf_at(vm, leaf_slot(address));
    if (!leaf) { return; }
    uint64_t *entry = &leaf->entries[page_slot(address)];
    if (arch_user_pte_valid(*entry) && !arch_user_pte_accessed(*entry)) {
        *entry = arch_user_pte_set_accessed(*entry, true);
        mmu_invalidate_asid(asid);
    }
}

/* Swap out up to SWAP_RUN cold pages per call: with a disk area they go to
 * consecutive slots in one write (task 535), else one page at a time. */
enum { SWAP_RUN = 16 };
struct swap_candidate {
    struct user_vm_leaf *leaf;
    unsigned index;
};

static unsigned commit_swap(struct user_vm_space *vm, uint16_t asid, struct swap_candidate *run, unsigned count)
{
    uint64_t physical[SWAP_RUN];
    for (unsigned k = 0; k < count; ++k) { physical[k] = run[k].leaf->pages[run[k].index]->physical; }
    unsigned first = count > 1 ? page_swap_store_run(physical, count) : 0;
    if (!first) {
        count = 1;
        first = page_swap_store((const void *)(uintptr_t)physical[0]);
        if (!first) { return 0; }
    }
    uint64_t previous[SWAP_RUN];
    for (unsigned k = 0; k < count; ++k) {
        previous[k] = run[k].leaf->entries[run[k].index];
        run[k].leaf->entries[run[k].index] = 0;
    }
    mmu_invalidate_asid(asid);
    unsigned done = 0;
    for (unsigned k = 0; k < count; ++k) {
        struct vm_page *page = run[k].leaf->pages[run[k].index];
        if (!page_free(page->physical)) {
            page_swap_release(first + k);
            run[k].leaf->entries[run[k].index] = previous[k];
            mmu_invalidate_asid(asid);
            continue;
        }
        page->physical = 0;
        page->swap = first + k;
        --vm->resident;
        ++vm->swapped;
        ++done;
    }
    vm->reclaim_leaf = run[count - 1].leaf->index;
    vm->reclaim_offset = run[count - 1].index + 1;
    return done;
}

/* A 2 MiB block cannot be swapped. When an address space has no page to
 * swap, split one transparent block into pages so a later pass can age and
 * page them out (task 567). */
static void split_for_reclaim(struct user_vm_space *vm, uint16_t asid)
{
    for (struct user_vm_block *block = vm->blocks; block; block = block->next) {
        uint64_t base = USER_MMAP_BASE + (uint64_t)block->index * UOS_HUGE_PAGE_SIZE;
        if (!block->transparent || io_pinned(vm, base, base + UOS_HUGE_PAGE_SIZE)) { continue; }
        if (split_block(vm, asid, block)) { ++thp_reclaim_splits; }
        return;
    }
}

bool user_vm_reclaim(struct user_vm_space *vm, uint16_t asid, uint64_t skip, bool age)
{
    if (!page_swap_available()) { return false; }
    if (!vm->leaves) {
        split_for_reclaim(vm, asid);
        return false;
    }
    struct user_vm_leaf *first = leaf_at(vm, vm->reclaim_leaf);
    unsigned start = first ? vm->reclaim_offset : 0, offset = start, limit = LEAF_PAGES;
    if (!first) { first = vm->leaves; }
    unsigned wanted = page_swap_has_disk() ? SWAP_RUN : 1, count = 0;
    struct swap_candidate run[SWAP_RUN];
    bool aged = false, wrapped = false;
    struct user_vm_leaf *leaf = first;
    for (;;) {
        for (unsigned i = offset; i < limit && count < wanted; ++i) {
            struct vm_page *page = leaf->pages[i];
            if (!page || page->swap || page->refs != 1 || page->identity || page->image) { continue; }
            uint64_t address = leaf_base(leaf) + i * PAGE_SIZE;
            const struct user_vma *area = area_at(vm, address);
            if (address == skip || area->file || area->elf || area->jit ||
                io_pinned(vm, address, address + PAGE_SIZE)) {
                continue;
            }
            uint64_t *entry = &leaf->entries[i];
            if (arch_user_pte_accessed(*entry)) {
                if (age) {
                    *entry = arch_user_pte_set_accessed(*entry, false);
                    aged = true;
                }
                continue;
            }
            run[count++] = (struct swap_candidate){leaf, i};
        }
        if (count == wanted || wrapped) { break; }
        leaf = leaf->next ? leaf->next : vm->leaves;
        offset = 0;
        if (leaf == first) {
            if (!start) { break; }
            wrapped = true;
            limit = start;
        }
    }
    if (count) { return commit_swap(vm, asid, run, count) != 0; }
    if (aged) { mmu_invalidate_asid(asid); }
    split_for_reclaim(vm, asid);
    return false;
}

bool user_vm_restore_disk(struct user_vm_space *vm, uint16_t asid)
{
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            struct vm_page *old = leaf->pages[i];
            if (!old || !page_swap_is_disk(old->swap)) { continue; }
            enum user_vm_fault_result result = USER_VM_FAULT_DENIED;
            struct vm_page *page = new_page(&result);
            if (!page) { return false; }
            if (!page_swap_load(old->swap, (void *)(uintptr_t)page->physical)) {
                (void)put_page(page);
                return false;
            }
            const struct user_vma *area = area_at(vm, leaf_base(leaf) + i * PAGE_SIZE);
            leaf->entries[i] = descriptor(page, area->protection);
            leaf->pages[i] = page;
            ++vm->resident;
            --vm->swapped;
            mmu_invalidate_asid(asid);
            if (!put_page(old)) { return false; }
        }
    }
    return true;
}

static struct vm_page *share_image_page(struct vm_page *page)
{
    struct vm_page *candidate = find_image_page((const void *)(uintptr_t)page->physical, PAGE_SIZE);
    if (candidate) {
        (void)put_page(page);
        return candidate;
    }
    cache_image_page(page);
    return page;
}
unsigned user_vm_image_shared(unsigned *references)
{
    unsigned pages = 0;
    *references = 0;
    for (const struct vm_page *page = image_pages; page; page = page->next) {
        ++pages;
        *references += page->refs;
    }
    return pages;
}
static bool release_image_backing(struct elf_backing *image)
{
    if (!image || --image->refs) { return true; }
    if (image->share) {
        struct elf_backing **link = &image_backings;
        while (*link && *link != image) { link = &(*link)->next; }
        if (*link != image) { return false; }
        *link = image->next;
    }
    return kfree(image);
}
bool user_vm_load_cached_segment(
    struct user_vm_space *vm, uint64_t *root, const struct app_segment *segment, const unsigned char *file, bool share,
    unsigned inode, uint64_t revision)
{
    bool write = (segment->flags & APP_PF_W) != 0, execute = (segment->flags & APP_PF_X) != 0;
    unsigned protection = UOS_READ | (write ? UOS_WRITE : 0);
    if (user_vm_map(
            vm, root, segment->vaddr, segment->memsz, protection, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0, 0, false) < 0) {
        return false;
    }
    struct user_vma *area = area_at(vm, segment->vaddr);
    area->elf = true;
    area->ceiling = area->protection = protection | (execute ? VM_EXEC : 0);
    if (!segment->filesz) { return true; }
    share = share && !write;
    const unsigned char *data = file + segment->offset;
    if (share) {
        for (struct elf_backing *cached = image_backings; cached; cached = cached->next) {
            if (cached->bytes == segment->filesz && crypto_equal(cached->data, data, cached->bytes)) {
                ++cached->refs;
                if (inode) {
                    cached->inode = inode;
                    cached->revision = revision;
                    cached->file_offset = segment->offset;
                }
                area->image = cached;
                return true;
            }
        }
    }
    struct elf_backing *backing = kvmalloc(sizeof(*backing) + segment->filesz);
    if (!backing) { return false; }
    backing->refs = 1;
    backing->bytes = segment->filesz;
    backing->inode = share ? inode : 0;
    backing->revision = revision;
    backing->file_offset = segment->offset;
    backing->share = share;
    backing->next = NULL;
    memcpy(backing->data, data, segment->filesz);
    if (share) {
        backing->next = image_backings;
        image_backings = backing;
    }
    area->image = backing;
    return true;
}

bool user_vm_load_segment(
    struct user_vm_space *vm, uint64_t *root, const struct app_segment *segment, const unsigned char *file, bool share)
{ return user_vm_load_cached_segment(vm, root, segment, file, share, 0, 0); }
bool user_vm_executable(const struct user_vm_space *vm, uint64_t address)
{
    const struct user_vma *area = area_at(vm, address);
    return area && (area->protection & VM_EXEC);
}
bool user_vm_discardable(const struct user_vm_space *vm)
{
    for (const struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            const struct vm_page *page = leaf->pages[i];
            if (page && page->dirty) { return false; }
        }
    }
    return true;
}
bool user_vm_move_page(struct user_vm_space *vm, uint16_t asid, uint64_t source, uint64_t destination)
{
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            struct vm_page *page = leaf->pages[i];
            if (!page || page->swap || page->physical != source || page->refs != 1 || page->identity || page->image ||
                (leaf->entries[i] && arch_user_pte_executable(leaf->entries[i]))) {
                continue;
            }
            uint64_t address = leaf_base(leaf) + i * PAGE_SIZE;
            const struct user_vma *area = area_at(vm, address);
            if ((area && area->jit) || io_pinned(vm, address, address + PAGE_SIZE)) { continue; }
            if (destination) {
                uint64_t entry = leaf->entries[i];
                leaf->entries[i] = 0;
                mmu_invalidate_asid(asid);
                memcpy((void *)(uintptr_t)destination, (const void *)(uintptr_t)source, PAGE_SIZE);
                page->physical = destination;
                if (entry) {
                    leaf->entries[i] = arch_user_pte_relocate(entry, destination);
                    mmu_invalidate_asid(asid);
                }
            }
            return true;
        }
    }
    return false;
}

static bool covered(const struct user_vm_space *vm, uint64_t first, uint64_t end, unsigned protection)
{
    for (const struct user_vma *area = area_at(vm, first); area && area->first <= first; area = area->next) {
        if (protection & ~area->ceiling) { return false; }
        first = area->end;
        if (first >= end) { return true; }
    }
    return false;
}

static bool leaf_range(const struct user_vm_leaf *leaf, uint64_t first, uint64_t end, unsigned *low, unsigned *high)
{
    uint64_t base = leaf_base(leaf), limit = base + LEAF_PAGES * PAGE_SIZE;
    if (base >= end || limit <= first) { return false; }
    *low = first > base ? (unsigned)((first - base) / PAGE_SIZE) : 0;
    *high = end < limit ? (unsigned)((end - base) / PAGE_SIZE) : LEAF_PAGES;
    return true;
}

static enum fs_result
sync_area(const struct user_vm_space *vm, const struct user_vma *area, uint64_t first, uint64_t end)
{
    const struct mapped_file *file = area->file;
    if (!file || !area->shared) { return FS_OK; }
    if (!(area->ceiling & UOS_WRITE)) { return kfile_sync_mapping(file->owner, file->pin); }
    bool wrote = false;
    for (const struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        unsigned low, high;
        if (!leaf_range(leaf, first, end, &low, &high)) { continue; }
        for (unsigned i = low; i < high; ++i) {
            const struct vm_page *page = leaf->pages[i];
            if (!page || !page->dirty) { continue; }
            enum fs_result result = kfile_write_mapping(
                file->owner, file->pin, (const void *)(uintptr_t)page->physical, file_bytes(file, page->offset),
                page->offset);
            if (result != FS_OK) { return result; }

            wrote = true;
        }
    }
    enum fs_result result = kfile_sync_mapping(file->owner, file->pin);
    if (!wrote) { return result; }
    if (result != FS_OK) { return result; }
    for (const struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        unsigned low, high;
        if (!leaf_range(leaf, first, end, &low, &high)) { continue; }
        for (unsigned i = low; i < high; ++i) {
            struct vm_page *page = leaf->pages[i];
            if (page && page->dirty) { clean_file_page(page); }
        }
    }
    mmu_tlb_sync();
    return FS_OK;
}

int64_t user_vm_sync(const struct user_vm_space *vm, uint64_t first, uint64_t bytes)
{
    uint64_t end;
    if (!extent(first, bytes, &end)) { return UOS_ERROR; }
    if (!covered(vm, first, end, 0)) { return UOS_ENOENT; }
    for (const struct user_vma *area = area_at(vm, first); area && first < end; area = area->next) {
        enum fs_result result = sync_area(vm, area, first, area->end < end ? area->end : end);
        if (result != FS_OK) { return file_error(result); }
        first = area->end;
    }
    return 0;
}

bool user_vm_sync_files(const struct user_vm_space *vm)
{
    for (const struct user_vma *area = vm->areas; area; area = area->next) {
        if (area->file && sync_area(vm, area, area->first, area->end) != FS_OK) { return false; }
    }
    return true;
}

static void split_area(struct user_vma *area, uint64_t cut, struct user_vma *right)
{
    *right = *area;
    right->first = cut;
    right->offset += cut - area->first;
    area->end = cut;
    area->next = right;
    if (area->file) { ++area->file->refs; }
    if (area->image) { ++area->image->refs; }
    if (area->shm) {
        ++area->shm->refs;
        ++area->shm->mappings;
    }
}

static bool split_range(struct user_vm_space *vm, uint64_t first, uint64_t end)
{
    struct user_vma *left = area_at(vm, first), *right = area_at(vm, end - 1);
    bool split_first = first != left->first, split_end = end != right->end;
    struct user_vma *low = split_first ? kmalloc(sizeof(*low)) : NULL;
    struct user_vma *high = split_end ? kmalloc(sizeof(*high)) : NULL;
    if ((split_first && !low) || (split_end && !high)) {
        (void)kfree(low);
        (void)kfree(high);
        return false;
    }
    if (low) {
        split_area(left, first, low);
        vm->index = index_insert(vm->index, low);
        if (right == left) { right = low; }
    }
    if (high) {
        split_area(right, end, high);
        vm->index = index_insert(vm->index, high);
    }
    return true;
}

static bool block_boundaries(const struct user_vm_space *vm, uint64_t first, uint64_t end)
{
    const struct user_vma *left = area_at(vm, first), *right = area_at(vm, end - 1);
    return (!left || !left->huge || !(first % UOS_HUGE_PAGE_SIZE)) &&
        (!right || !right->huge || !(end % UOS_HUGE_PAGE_SIZE));
}

static uint64_t block_base(const struct user_vm_block *block)
{ return USER_MMAP_BASE + (uint64_t)block->index * UOS_HUGE_PAGE_SIZE; }

static void discard_split_leaf(struct user_vm_leaf *leaf)
{
    for (unsigned i = 0; i < LEAF_PAGES; ++i) { (void)kfree(leaf->pages[i]); }
    (void)free_leaf(leaf);
}

/* Build the replacement L3 table without changing the live block mapping. */
static struct user_vm_leaf *prepare_split_leaf(
    const struct user_vm_space *vm, const struct user_vm_block *block, unsigned drop_first, unsigned drop_end)
{
    struct user_vm_leaf *leaf = new_leaf(block->index, NULL);
    if (!leaf) { return NULL; }
    leaf->split_physical = block->physical;
    const struct user_vma *area = area_at(vm, block_base(block));
    unsigned protection = area ? area->protection : 0;
    for (unsigned i = 0; i < LEAF_PAGES; ++i) {
        if (i >= drop_first && i < drop_end) { continue; }
        struct vm_page *page = kmalloc(sizeof(*page));
        if (!page) {
            discard_split_leaf(leaf);
            return NULL;
        }
        *page = (struct vm_page){.physical = block->physical + (uint64_t)i * PAGE_SIZE, .refs = 1};
        leaf->pages[i] = page;
        leaf->entries[i] = descriptor(page, protection);
        ++leaf->used;
    }
    return leaf;
}

static bool
replace_block_with_leaf(struct user_vm_space *vm, uint16_t asid, struct user_vm_block *block, struct user_vm_leaf *leaf)
{
    struct user_vm_block **link = &vm->blocks;
    while (*link != block) { link = &(*link)->next; }
    *link = block->next;
    vm->middle[block->index] = 0; /* break before make */
    if (asid) { mmu_invalidate_asid(asid); }
    vm->middle[block->index] = arch_user_pte_table((uintptr_t)leaf->entries);
    leaf->next = vm->leaves;
    vm->leaves = leaf;
    ++vm->table_pages;
    if (asid) { mmu_invalidate_asid(asid); }
    ++thp_splits;
    return kfree(block);
}

static bool split_block(struct user_vm_space *vm, uint16_t asid, struct user_vm_block *block)
{
    struct user_vm_leaf *leaf = prepare_split_leaf(vm, block, 0, 0);
    return leaf && replace_block_with_leaf(vm, asid, block, leaf);
}

/* Split each transparent block that [first, end) covers only in part. */
static bool split_partial_blocks(struct user_vm_space *vm, uint16_t asid, uint64_t first, uint64_t end)
{
    for (struct user_vm_block *block = vm->blocks, *next; block; block = next) {
        next = block->next;
        uint64_t base = block_base(block);
        bool overlaps = base < end && first < base + UOS_HUGE_PAGE_SIZE;
        bool whole = base >= first && end - base >= UOS_HUGE_PAGE_SIZE;
        if (block->transparent && overlaps && !whole && !split_block(vm, asid, block)) { return false; }
    }
    return true;
}

static bool free_user_run(uint64_t physical, unsigned pages)
{
    for (unsigned i = 0; i < pages; ++i) { (void)page_zero(physical + (uint64_t)i * PAGE_SIZE); }
    return page_free_run(physical, pages);
}

/* Only the two range boundaries can cut through a block. Prepare both
 * survivor tables and the VMA splits before removing any translations. */
static bool split_unmap_range(struct user_vm_space *vm, uint16_t asid, uint64_t first, uint64_t end, bool *clean)
{
    struct unmap_split {
        struct user_vm_block *block;
        struct user_vm_leaf *leaf;
        unsigned low, high;
    } splits[2];
    unsigned count = 0;
    unsigned slots[2] = {leaf_slot(first), leaf_slot(end - 1)};
    for (unsigned i = 0; i < (slots[0] == slots[1] ? 1u : 2u); ++i) {
        struct user_vm_block *block = block_at(vm, slots[i]);
        if (!block || !block->transparent) { continue; }
        uint64_t base = block_base(block);
        unsigned low = first > base ? (unsigned)((first - base) / PAGE_SIZE) : 0;
        unsigned high = end < base + UOS_HUGE_PAGE_SIZE ? (unsigned)((end - base) / PAGE_SIZE) : LEAF_PAGES;
        if (!low && high == LEAF_PAGES) { continue; }
        struct user_vm_leaf *leaf = prepare_split_leaf(vm, block, low, high);
        if (!leaf) { goto fail; }
        splits[count++] = (struct unmap_split){block, leaf, low, high};
    }
    if (!split_range(vm, first, end)) { goto fail; }
    for (unsigned i = 0; i < count; ++i) {
        struct unmap_split *split = &splits[i];
        uint64_t physical = split->block->physical + (uint64_t)split->low * PAGE_SIZE;
        unsigned pages = split->high - split->low;
        *clean = replace_block_with_leaf(vm, asid, split->block, split->leaf) && *clean;
        vm->resident -= pages;
        *clean = free_user_run(physical, pages) && *clean;
    }
    return true;
fail:
    for (unsigned i = 0; i < count; ++i) { discard_split_leaf(splits[i].leaf); }
    return false;
}

/* Only coalesce pages at their original positions in one huge allocation.
 * A fault, swap-in or CoW can replace a survivor with an unrelated frame. */
static bool private_split_page(const struct user_vm_leaf *leaf, unsigned slot)
{
    const struct vm_page *page = leaf->pages[slot];
    return page && page->refs == 1 && !page->swap && !page->identity && !page->image &&
        page->physical == leaf->split_physical + (uint64_t)slot * PAGE_SIZE;
}

static bool release_unmapped_pages(struct user_vm_leaf *leaf, unsigned low, unsigned high)
{
    bool clean = true;
    for (unsigned i = low; i < high;) {
        if (!leaf->pages[i]) {
            ++i;
            continue;
        }
        unsigned end = i;
        if (leaf->split_physical) {
            while (end < high && private_split_page(leaf, end)) { ++end; }
        }
        if (end - i < 2) {
            clean = put_page(leaf->pages[i]) && clean;
            leaf->pages[i++] = NULL;
            continue;
        }
        clean = free_user_run(leaf->pages[i]->physical, end - i) && clean;
        for (; i < end; ++i) {
            clean = kfree(leaf->pages[i]) && clean;
            leaf->pages[i] = NULL;
        }
    }
    return clean;
}

void user_vm_set_thp(bool enabled) { thp_enabled = enabled; }

bool user_vm_split_transparent(struct user_vm_space *vm, uint16_t asid)
{
    for (struct user_vm_block *block = vm->blocks, *next; block; block = next) {
        next = block->next;
        if (block->transparent && !split_block(vm, asid, block)) { return false; }
    }
    return true;
}

/* A leaf whose 512 pages are all private, resident, unshared anonymous
 * pages of one read-write area that covers the whole 2 MiB slot. */
static bool collapsible(const struct user_vm_space *vm, const struct user_vm_leaf *leaf)
{
    uint64_t base = leaf_base(leaf);
    const struct user_vma *area = area_at(vm, base);
    if (leaf->used != LEAF_PAGES || !area || area->file || area->elf || area->image || area->shared || area->jit ||
        area->huge || area->nohuge || area->protection != (UOS_READ | UOS_WRITE) || base < area->first ||
        area->end - base < UOS_HUGE_PAGE_SIZE || io_pinned(vm, base, base + UOS_HUGE_PAGE_SIZE)) {
        return false;
    }
    for (unsigned i = 0; i < LEAF_PAGES; ++i) {
        const struct vm_page *page = leaf->pages[i];
        if (!page || page->swap || page->refs != 1 || page->identity || page->image || !(leaf->entries[i] & 1)) {
            return false;
        }
    }
    return true;
}

unsigned user_vm_collapse(struct user_vm_space *vm, uint16_t asid, unsigned budget)
{
    unsigned done = 0;
    if (!thp_enabled || !vm->middle) { return 0; }
    for (struct user_vm_leaf **link = &vm->leaves; *link && done < budget;) {
        struct user_vm_leaf *leaf = *link;
        if (!collapsible(vm, leaf)) {
            link = &leaf->next;
            continue;
        }
        struct page_reclaim_stats memory = page_reclaim_stats();
        if (memory.free < memory.high + 2 * LEAF_PAGES) { break; }
        struct user_vm_block *block = allocate_block(leaf->index);
        if (!block) { break; }
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            memcpy(
                (void *)(uintptr_t)(block->physical + (uint64_t)i * PAGE_SIZE),
                (const void *)(uintptr_t)leaf->pages[i]->physical, PAGE_SIZE);
        }
        const struct user_vma *area = area_at(vm, leaf_base(leaf));
        vm->middle[leaf->index] = 0; /* break before make */
        if (asid) { mmu_invalidate_asid(asid); }
        *link = leaf->next;
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            (void)put_page(leaf->pages[i]);
            leaf->pages[i] = NULL;
        }
        (void)free_leaf(leaf);
        --vm->table_pages;
        vm->resident -= LEAF_PAGES;
        block->transparent = true;
        attach_block(vm, block, area->protection);
        if (asid) { mmu_invalidate_asid(asid); }
        ++thp_collapses;
        ++done;
    }
    return done;
}

uint64_t user_vm_mapped_bytes(const struct user_vm_space *vm)
{
    uint64_t bytes = 0;
    for (const struct user_vma *area = vm->areas; area; area = area->next) { bytes += area->end - area->first; }
    return bytes;
}

struct user_vm_thp_stats user_vm_thp_stats(void)
{
    return (struct user_vm_thp_stats){thp_enabled,   thp_blocks,    thp_splits,
                                      thp_fallbacks, thp_collapses, thp_reclaim_splits};
}

static void protect_pages(struct user_vm_space *vm, uint16_t asid, uint64_t first, uint64_t end, unsigned protection)
{
    bool changed = false;
    for (struct user_vm_block *block = vm->blocks; block; block = block->next) {
        uint64_t base = block_base(block);
        if (base >= first && base < end) {
            vm->middle[block->index] = 0;
            changed = true;
        }
    }
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        unsigned low, high;
        if (!leaf_range(leaf, first, end, &low, &high)) { continue; }
        for (unsigned i = low; i < high; ++i) {
            if (leaf->entries[i]) {
                leaf->entries[i] = 0;
                changed = true;
            }
        }
    }
    if (changed) { mmu_invalidate_asid(asid); }
    if (!protection) { return; }
    for (struct user_vm_block *block = vm->blocks; block; block = block->next) {
        uint64_t base = block_base(block);
        if (base >= first && base < end) { vm->middle[block->index] = block_descriptor(block->physical, protection); }
    }
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        unsigned low, high;
        if (!leaf_range(leaf, first, end, &low, &high)) { continue; }
        for (unsigned i = low; i < high; ++i) {
            struct vm_page *page = leaf->pages[i];
            uint64_t address = leaf_base(leaf) + (uint64_t)i * PAGE_SIZE;
            const struct user_vma *area = area_at(vm, address);
            if (page && area &&
                (!area->file || area->offset + address - area->first < current_file_bytes(area->file))) {
                leaf->entries[i] = descriptor(page, UOS_READ | (protection & VM_EXEC));
                changed = true;
            }
        }
    }
    if (changed) { mmu_invalidate_asid(asid); }
}

static int64_t seal_jit(struct user_vm_space *vm, uint16_t asid, uint64_t first, uint64_t end)
{
    struct user_vma *area = area_at(vm, first);
    if (!area || !area->jit || area->first != first || area->end != end || area->protection != (UOS_READ | UOS_WRITE)) {
        return UOS_EACCES;
    }
    uint64_t physical[JIT_MAX_PAGES];
    unsigned count = 0;
    for (uint64_t address = first; address < end; address += PAGE_SIZE) {
        struct user_vm_leaf *leaf = leaf_at(vm, leaf_slot(address));
        struct vm_page *page = leaf ? leaf->pages[page_slot(address)] : NULL;
        if (!page || page->refs != 1 || page->swap || count == JIT_MAX_PAGES) { return UOS_EFAULT; }
        physical[count++] = page->physical;
    }
    area->protection = area->ceiling = UOS_READ | VM_EXEC;
    protect_pages(vm, asid, first, end, 0);
    for (unsigned i = 0; i < count; ++i) { mmu_clean_user_code(physical[i]); }
    mmu_publish_user_code();
    protect_pages(vm, asid, first, end, area->protection);
    return 0;
}

int64_t user_vm_protect(struct user_vm_space *vm, uint16_t asid, uint64_t address, uint64_t bytes, uint64_t protection)
{
    uint64_t end;
    if (!extent(address, bytes, &end) || !block_boundaries(vm, address, end)) { return UOS_ERROR; }
    if (io_pinned(vm, address, end)) { return UOS_EBUSY; }
    if (protection == (UOS_READ | VM_EXEC)) { return seal_jit(vm, asid, address, end); }
    if (!rights(protection)) { return UOS_ERROR; }
    if (!covered(vm, address, end, 0)) { return UOS_ENOENT; }
    if (!covered(vm, address, end, (unsigned)protection)) { return UOS_EACCES; }
    if (!split_partial_blocks(vm, asid, address, end) || !split_range(vm, address, end)) { return UOS_ENOMEM; }
    for (struct user_vma *area = area_at(vm, address); area && area->first < end; area = area->next) {
        area->protection = (unsigned)protection;
    }
    protect_pages(vm, asid, address, end, (unsigned)protection);
    return 0;
}

static bool free_area(struct user_vma *area)
{
    struct mapped_file *file = area->file;
    bool clean = true;
    if (file && !--file->refs) {
        clean = kfile_close(file->owner, file->pin) == FS_OK;
        clean = kfree(file) && clean;
    }
    clean = release_image_backing(area->image) && clean;
    if (area->shm) {
        --area->shm->mappings;
        clean = user_shm_put(area->shm) && clean;
    }
    return kfree(area) && clean;
}

int64_t user_vm_unmap(struct user_vm_space *vm, uint64_t *root, uint16_t asid, uint64_t first, uint64_t bytes)
{
    uint64_t end;
    if (!extent(first, bytes, &end) || !block_boundaries(vm, first, end)) { return UOS_ERROR; }
    if (io_pinned(vm, first, end)) { return UOS_EBUSY; }
    int64_t result = user_vm_sync(vm, first, bytes);
    if (result) { return result; }
    bool changed = false, clean = true;
    if (!split_unmap_range(vm, asid, first, end, &clean)) { return UOS_ENOMEM; }
    if (vm->pending) {
        uint64_t base = block_base(vm->pending);
        if (base < end && first < base + UOS_HUGE_PAGE_SIZE) { clean = discard_pending(vm) && clean; }
    }
    struct user_vm_block *retired = NULL, **block_link = &vm->blocks;
    while (*block_link) {
        struct user_vm_block *block = *block_link;
        uint64_t base = block_base(block);
        if (base < first || base >= end) {
            block_link = &block->next;
            continue;
        }
        *block_link = block->next;
        vm->middle[block->index] = 0;
        vm->resident -= LEAF_PAGES;
        changed = true;
        block->next = retired;
        retired = block;
    }
    for (struct user_vm_leaf *leaf = vm->leaves; leaf; leaf = leaf->next) {
        unsigned low, high;
        if (!leaf_range(leaf, first, end, &low, &high)) { continue; }
        for (unsigned i = low; i < high; ++i) {
            if (!leaf->pages[i]) { continue; }
            leaf->entries[i] = 0;
            --leaf->used;
            changed = true;
            if (leaf->pages[i]->swap) {
                --vm->swapped;
            } else {
                --vm->resident;
            }
        }
        if (!leaf->used) { vm->middle[leaf->index] = 0; }
    }
    if (!vm->resident && !vm->swapped) { root[ROOT_SLOT] = 0; }
    if (changed) { mmu_invalidate_asid(asid); }
    while (retired) {
        struct user_vm_block *block = retired;
        retired = block->next;
        clean = release_block(block) && clean;
    }
    struct user_vm_leaf **leaf_link = &vm->leaves;
    while (*leaf_link) {
        struct user_vm_leaf *leaf = *leaf_link;
        unsigned low, high;
        if (leaf_range(leaf, first, end, &low, &high)) { clean = release_unmapped_pages(leaf, low, high) && clean; }
        if (!leaf->used) {
            *leaf_link = leaf->next;
            clean = free_leaf(leaf) && clean;
            --vm->table_pages;
        } else {
            leaf_link = &leaf->next;
        }
    }
    if (!vm->resident && !vm->swapped && vm->middle) {
        clean = release_table(vm->middle) && clean;
        vm->middle = NULL;
        --vm->table_pages;
    }
    struct user_vma **link = &vm->areas;
    while (*link && (*link)->first < first) { link = &(*link)->next; }
    while (*link && (*link)->first < end) {
        struct user_vma *area = *link;
        *link = area->next;
        vm->index = index_remove(vm->index, area);
        clean = free_area(area) && clean;
    }
    return clean ? 0 : UOS_ERROR;
}

bool user_vm_destroy(struct user_vm_space *vm, bool sync)
{
    bool clean = true;
    for (const struct user_vma *area = vm->areas; sync && area; area = area->next) {
        clean = (sync_area(vm, area, area->first, area->end) == FS_OK) && clean;
    }
    while (vm->leaves) {
        struct user_vm_leaf *leaf = vm->leaves;
        vm->leaves = leaf->next;
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            if (leaf->pages[i]) { clean = put_page(leaf->pages[i]) && clean; }
        }
        clean = free_leaf(leaf) && clean;
    }
    while (vm->blocks) {
        struct user_vm_block *block = vm->blocks;
        vm->blocks = block->next;
        clean = release_block(block) && clean;
    }
    clean = discard_pending(vm) && clean;
    clean = release_table(vm->middle) && clean;
    while (vm->areas) {
        struct user_vma *area = vm->areas;
        vm->areas = area->next;
        clean = free_area(area) && clean;
    }
    *vm = (struct user_vm_space){0};
    return clean;
}

bool user_vm_restrict(struct user_vm_space *vm, uint16_t asid)
{
    for (const struct user_vma *area = vm->areas; area; area = area->next) {
        if (sync_area(vm, area, area->first, area->end) != FS_OK) { return false; }
    }
    for (struct user_vma *area = vm->areas; area; area = area->next) {
        if (!area->shared) { continue; }
        area->ceiling &= ~UOS_WRITE;
        if (!(area->protection & UOS_WRITE)) { continue; }
        area->protection &= ~UOS_WRITE;
        protect_pages(vm, asid, area->first, area->end, area->protection);
    }
    return true;
}

/* Task 579: every area is private anonymous memory a checkpoint can copy. */
bool user_vm_plain_anonymous(const struct user_vm_space *space)
{
    for (const struct user_vma *area = space->areas; area; area = area->next) {
        if (area->file || area->shm || area->image || area->elf || area->jit || area->huge || area->shared) {
            return false;
        }
    }
    return !space->swapped && !space->pending;
}

bool user_vm_external(const struct user_vm_space *space)
{
    for (const struct user_vma *area = space->areas; area; area = area->next) {
        if (area->file || area->shared) { return true; }
    }
    return false;
}

bool user_vm_clone(struct user_vm_space *target, uint64_t *root, const struct user_vm_space *source)
{
    struct user_vma **link = &target->areas;
    for (const struct user_vma *area = source->areas; area; area = area->next) {
        if (area->jit) { goto fail; }
        struct user_vma *copy = kmalloc(sizeof(*copy));
        if (!copy) { goto fail; }
        *copy = *area;
        copy->next = NULL;
        if (copy->file) { ++copy->file->refs; }
        if (copy->image) { ++copy->image->refs; }
        if (copy->shm) {
            ++copy->shm->refs;
            ++copy->shm->mappings;
        }
        *link = copy;
        link = &copy->next;
        target->index = index_insert(target->index, copy);
    }
    if (source->middle && !(target->middle = table_page())) { goto fail; }
    target->table_pages = target->middle != NULL;
    for (const struct user_vm_block *block = source->blocks; block; block = block->next) {
        struct user_vm_block *copy = allocate_block(block->index);
        if (!copy) { goto fail; }
        memcpy((void *)(uintptr_t)copy->physical, (const void *)(uintptr_t)block->physical, UOS_HUGE_PAGE_SIZE);
        copy->transparent = block->transparent;
        attach_block(target, copy, area_at(source, block_base(block))->protection);
    }
    for (const struct user_vm_leaf *leaf = source->leaves; leaf; leaf = leaf->next) {
        struct user_vm_leaf *copy = new_leaf(leaf->index, NULL);
        if (!copy) { goto fail; }
        copy->next = target->leaves;
        target->leaves = copy;
        target->middle[copy->index] = arch_user_pte_table((uintptr_t)copy->entries);
        ++target->table_pages;
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            struct vm_page *page = leaf->pages[i];
            if (!page) { continue; }
            const struct user_vma *area = area_at(source, leaf_base(leaf) + i * PAGE_SIZE);
            ++page->refs;
            copy->pages[i] = page;
            copy->entries[i] = area->shared || !leaf->entries[i]
                ? leaf->entries[i]
                : descriptor(page, area->protection & (UOS_READ | VM_EXEC));
            ++copy->used;
            if (page->swap) {
                ++target->swapped;
            } else {
                ++target->resident;
            }
        }
    }
    if (user_vm_install(target, root)) { return true; }
fail:
    (void)user_vm_destroy(target, false);
    return false;
}

void user_vm_cow_parent(struct user_vm_space *vm, uint16_t asid)
{
    for (const struct user_vma *area = vm->areas; area; area = area->next) {
        if (!area->huge && !area->shared && (area->protection & UOS_WRITE)) {
            protect_pages(vm, asid, area->first, area->end, UOS_READ);
        }
    }
}

unsigned user_vm_mark_owned(const struct user_vm_space *space, bool mark)
{
    unsigned pages = mark ? space->table_pages + (space->pending ? LEAF_PAGES : 0) : 0;
    for (const struct user_vm_block *block = space->blocks; mark && block; block = block->next) { pages += LEAF_PAGES; }
    for (const struct user_vm_leaf *leaf = space->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            struct vm_page *page = leaf->pages[i];
            if (!page || page->swap) { continue; }
            if (mark && !page->counted) { ++pages; }
            page->counted = mark;
        }
    }
    return pages;
}
unsigned user_vm_audit_frames(const struct user_vm_space *space, unsigned *bad)
{
    unsigned checked = 0;
    for (const struct user_vm_leaf *leaf = space->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            const struct vm_page *page = leaf->pages[i];
            if (!page || page->swap || !page->physical) { continue; }
            struct page_frame_info frame;
            ++checked;
            if (!page_frame_info(page->physical, &frame) || !frame.refs || frame.kind != PAGE_KIND_USER) { ++*bad; }
        }
    }
    return checked;
}
unsigned user_vm_owned_pages(const struct user_vm_space *const *spaces, unsigned count)
{
    unsigned pages = 0;
    for (unsigned i = 0; i < count; ++i) { pages += user_vm_mark_owned(spaces[i], true); }
    for (unsigned i = 0; i < count; ++i) { (void)user_vm_mark_owned(spaces[i], false); }
    return pages;
}

/* Called by the boot CPU with every affected address space quiesced. The
 * ordinary private anonymous write-fault path splits the retained page. */
struct anon_candidate {
    struct vm_page *page;
    uint64_t *entry;
    unsigned char hash[32];
};

static bool anon_candidate(const struct user_vm_space *vm, const struct user_vm_leaf *leaf, unsigned slot)
{
    const struct vm_page *page = leaf->pages[slot];
    uint64_t address = leaf_base(leaf) + slot * PAGE_SIZE;
    if (io_pinned(vm, address, address + PAGE_SIZE)) { return false; }
    const struct user_vma *area = area_at(vm, address);
    return area && area->protection == (UOS_READ | UOS_WRITE) && !area->file && !area->elf && !area->huge &&
        !area->jit && !area->shared && page && leaf->entries[slot] && page->physical && !page->identity &&
        !page->swap && !page->image && page->refs == 1;
}

static struct anon_candidate *
anon_bucket(struct anon_candidate buckets[128], const struct vm_page *page, unsigned char hash[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, (void *)(uintptr_t)page->physical, PAGE_SIZE);
    sha256_final(&sum, hash);
    return &buckets[hash[0] & 127];
}

unsigned user_vm_merge(struct user_vm_space *a, uint16_t asid_a, struct user_vm_space *b, uint16_t asid_b)
{
    struct anon_candidate *buckets = kcalloc(128, sizeof(*buckets));
    if (!buckets) { return 0; }
    for (struct user_vm_leaf *leaf = a->leaves; leaf; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES; ++i) {
            if (!anon_candidate(a, leaf, i)) { continue; }
            unsigned char hash[32];
            struct anon_candidate *target = anon_bucket(buckets, leaf->pages[i], hash);
            target->page = leaf->pages[i];
            target->entry = &leaf->entries[i];
            memcpy(target->hash, hash, sizeof(hash));
        }
    }
    unsigned merged = 0;
    for (struct user_vm_leaf *leaf = b->leaves; leaf && merged < 128; leaf = leaf->next) {
        for (unsigned i = 0; i < LEAF_PAGES && merged < 128; ++i) {
            if (!anon_candidate(b, leaf, i)) { continue; }
            struct vm_page *old = leaf->pages[i];
            unsigned char hash[32];
            struct anon_candidate *match = anon_bucket(buckets, old, hash);
            if (!match->page || !crypto_equal(hash, match->hash, 32) ||
                !crypto_equal((void *)(uintptr_t)old->physical, (void *)(uintptr_t)match->page->physical, PAGE_SIZE)) {
                continue;
            }
            ++match->page->refs;
            *match->entry = 0;
            leaf->entries[i] = 0;
            mmu_invalidate_asid(asid_a);
            mmu_invalidate_asid(asid_b);
            *match->entry = descriptor(match->page, UOS_READ);
            leaf->entries[i] = *match->entry;
            leaf->pages[i] = match->page;
            if (put_page(old)) { ++merged; }
        }
    }
    (void)kfree(buckets);
    return merged;
}

/* ---- shared memory objects (task 578) ---- */
static void (*shm_released)(const void *identity);

void user_shm_set_release(void (*released)(const void *identity)) { shm_released = released; }

struct user_shm *user_shm_create(void)
{
    struct user_shm *shm = kmalloc(sizeof(*shm));
    if (shm) { *shm = (struct user_shm){.refs = 1}; }
    return shm;
}

bool user_shm_get(struct user_shm *shm)
{
    if (shm->refs == UINT32_MAX) { return false; }
    ++shm->refs;
    return true;
}

bool user_shm_put(struct user_shm *shm)
{
    if (--shm->refs) { return true; }
    bool clean = true;
    for (unsigned i = 0; i < shm->capacity; ++i) {
        if (shm->page[i]) { clean = put_page(shm->page[i]) && clean; }
    }
    if (shm_released) { shm_released(shm); }
    if (shm->page) { clean = kfree(shm->page) && clean; }
    return kfree(shm) && clean;
}

uint64_t user_shm_bytes(const struct user_shm *shm) { return shm->bytes; }

int64_t user_shm_resize(struct user_shm *shm, uint64_t bytes)
{
    if (bytes > USER_SHM_MAX_BYTES) { return UOS_ENOSPC; }
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (bytes < shm->bytes && shm->mappings) { return UOS_EBUSY; }
    if (pages > shm->capacity) {
        struct vm_page **grown = kvmalloc(pages * sizeof(*grown));
        if (!grown) { return UOS_ENOMEM; }
        if (shm->page) {
            memcpy(grown, shm->page, shm->capacity * sizeof(*grown));
            (void)kfree(shm->page);
        }
        shm->page = grown;
        shm->capacity = (unsigned)pages;
    }
    for (uint64_t i = pages; i < shm->capacity; ++i) {
        if (shm->page[i]) {
            (void)put_page(shm->page[i]);
            shm->page[i] = NULL;
        }
    }
    /* Bytes past a shrunken end read as zero if the object grows again. */
    if (bytes < shm->bytes && bytes % PAGE_SIZE && shm->page[bytes / PAGE_SIZE]) {
        memset(
            (unsigned char *)(uintptr_t)shm->page[bytes / PAGE_SIZE]->physical + bytes % PAGE_SIZE, 0,
            PAGE_SIZE - bytes % PAGE_SIZE);
    }
    shm->bytes = bytes;
    return 0;
}

int64_t user_vm_map_shm(
    struct user_vm_space *vm, uint64_t *root, uint64_t address, uint64_t bytes, uint64_t protection, uint64_t flags,
    struct user_shm *shm, uint64_t offset, bool writable)
{
    uint64_t length, end;
    bool shared = flags == UOS_MAP_SHARED;
    if (!rights(protection) || !rounded(bytes, &length) || (!shared && flags != UOS_MAP_PRIVATE) ||
        offset % PAGE_SIZE || offset > USER_SHM_MAX_BYTES || length > USER_SHM_MAX_BYTES - offset ||
        (root[ROOT_SLOT] != (vm->middle ? arch_user_pte_table((uintptr_t)vm->middle) : 0))) {
        return UOS_ERROR;
    }
    unsigned ceiling = shared && !writable ? UOS_READ : UOS_READ | UOS_WRITE;
    if (protection & ~(uint64_t)ceiling) { return UOS_EACCES; }
    /* Pages are indexed up to the mapped end; faults past the size fail. */
    if ((offset + length) / PAGE_SIZE > shm->capacity) {
        uint64_t keep = shm->bytes;
        int64_t grown = user_shm_resize(shm, offset + length);
        if (grown) { return grown; }
        shm->bytes = keep;
    }
    struct user_vma **link;
    int64_t placed = place(vm, &address, bytes, length, PAGE_SIZE, &link, &end);
    if (placed) { return placed; }
    struct user_vma *area = kmalloc(sizeof(*area));
    if (!area || !user_shm_get(shm)) {
        (void)kfree(area);
        return UOS_ENOMEM;
    }
    ++shm->mappings;
    *area = (struct user_vma){
        .next = *link,
        .shm = shm,
        .first = address,
        .end = end,
        .offset = offset,
        .protection = (unsigned)protection,
        .ceiling = ceiling,
        .shared = shared};
    *link = area;
    vm->index = index_insert(vm->index, area);
    return (int64_t)address;
}
