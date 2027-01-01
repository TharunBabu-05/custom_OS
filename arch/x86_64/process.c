#include "runtime_internal.h"
#include "run_queue.h"

struct process *x86_find_process_locked(uint64_t pid)
{
    if (!pid) { return NULL; }
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        if (x86_processes[i].state != PROC_FREE && x86_processes[i].pid == pid) { return &x86_processes[i]; }
    }
    return NULL;
}

uint64_t x86_visible_pid(const struct process *p) { return p->local_pid ? p->local_pid : p->pid; }

struct process *x86_find_child_locked(const struct process *parent, uint64_t pid)
{
    if (!pid) { return NULL; }
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *child = &x86_processes[i];
        if (child->state != PROC_FREE && child->parent_pid == parent->pid && child->parent_view_pid == pid) {
            return child;
        }
    }
    return NULL;
}

static bool namespace_open(const struct process *p)
{
    if (p->cancel_pending) { return false; }
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        if ((p->namespace_mask & (1u << i)) && x86_processes[i].namespace_closing) { return false; }
    }
    return true;
}

static void namespace_inherit(struct process *parent, struct process *child, bool create)
{
    uint64_t visible = child->pid;
    if (parent->namespace_mask) {
        struct process *root = x86_find_process_locked(parent->namespace_root ? parent->pid : parent->namespace_owner);
        if (!root) { x86_fault(); }
        visible = root->next_namespace_pid++;
    }
    child->parent_view_pid = visible;
    child->local_pid = create ? 1 : visible;
    child->namespace_mask = parent->namespace_mask;
    child->namespace_owner = parent->namespace_owner;
    if (create) {
        child->namespace_mask |= 1u << (unsigned)(child - x86_processes);
        child->namespace_root = true;
        child->namespace_owner = child->pid;
        child->next_namespace_pid = 2;
    }
}

void x86_load_mm_cr3(const struct addr_space *mm)
{
    uintptr_t cr3 = mm ? (uintptr_t)mm->pml4 : (uintptr_t)x86_pml4;
    __asm__ volatile("mov %0,%%cr3" ::"r"(cr3) : "memory");
}

static bool shared_frame_locked(uint64_t address)
{
    for (unsigned m = 0; m < MM_SLOTS; ++m) {
        if (!x86_mms[m].active) { continue; }
        for (unsigned i = 0; i < USER_SLOTS; ++i) {
            if ((x86_mms[m].pt[i] & FRAME_ADDRESS) == address) { return true; }
        }
    }
    return false;
}

static void init_tables(struct addr_space *mm)
{
    memset(mm->pml4, 0, sizeof(mm->pml4));
    memset(mm->pdpt, 0, sizeof(mm->pdpt));
    memset(mm->pd, 0, sizeof(mm->pd));
    memset(mm->pt, 0, sizeof(mm->pt));
    memcpy(mm->pdpt, x86_pdpt, 4 * sizeof(uint64_t));
    mm->pdpt[4] = (uintptr_t)mm->pd | 7;
    mm->pdpt[X86_STORAGE_PDPT_SLOT] = x86_pdpt[X86_STORAGE_PDPT_SLOT];
    mm->pdpt[X86_USB_PDPT_SLOT] = x86_pdpt[X86_USB_PDPT_SLOT];
    mm->pml4[0] = (uintptr_t)mm->pdpt | 7;
    mm->pd[0] = (uintptr_t)mm->pt | 7;
}

struct addr_space *x86_mm_alloc_new(void)
{
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    for (unsigned i = 0; i < MM_SLOTS; ++i) {
        if (!x86_mms[i].active) {
            x86_mms[i].active = true;
            x86_mms[i].refcount = 1;
            memset(x86_mms[i].regions, 0, sizeof(x86_mms[i].regions));
            init_tables(&x86_mms[i]);
            x86_unlock(vg);
            return &x86_mms[i];
        }
    }
    x86_unlock(vg);
    return NULL;
}

void x86_mm_release(struct addr_space *mm)
{
    if (!mm) { return; }
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    if (!mm->active || --mm->refcount > 0) {
        x86_unlock(vg);
        return;
    }
    for (unsigned i = 0; i < USER_SLOTS; ++i) {
        if (!mm->pt[i]) { continue; }
        uint64_t physical = mm->pt[i] & FRAME_ADDRESS;
        mm->pt[i] = 0;
        if (!shared_frame_locked(physical) && !x86_pmm_free(physical)) { x86_fault(); }
    }
    memset(mm->regions, 0, sizeof(mm->regions));
    mm->active = false;
    x86_unlock(vg);
}

bool x86_break_cow_locked(struct addr_space *mm, unsigned slot, bool *need_shootdown)
{
    if (!mm || slot >= USER_SLOTS) { return false; }
    uint64_t entry = mm->pt[slot], old = entry & FRAME_ADDRESS;
    if ((entry & (PRESENT | USER | WRITABLE)) == (PRESENT | USER | WRITABLE)) {
        uint64_t va = USER_BASE + (uint64_t)slot * PAGE;
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
        return true;
    }
    if (!(entry & COW)) { return false; }
    uint64_t physical = old;
    bool copied = false;
    mm->pt[slot] = 0;
    if (shared_frame_locked(old)) {
        if (!x86_pmm_alloc(&physical)) {
            mm->pt[slot] = entry;
            return false;
        }
        memcpy((void *)(uintptr_t)physical, (const void *)(uintptr_t)old, PAGE);
        copied = true;
    }
    mm->pt[slot] = (entry & ~(FRAME_ADDRESS | (uint64_t)COW)) | physical | WRITABLE;
    uint64_t va = USER_BASE + (uint64_t)slot * PAGE;
    if (copied || mm->refcount > 1) {
        if (need_shootdown) { *need_shootdown = true; }
    } else {
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    }
    return true;
}

bool x86_copy_user_locked(
    struct addr_space *mm, uint64_t user_va, void *kernel_buf, size_t bytes, bool write, bool *need_shootdown)
{
    if (!bytes) { return true; }
    if (!mm || !kernel_buf || user_va < USER_BASE || user_va - USER_BASE >= USER_SLOTS * PAGE ||
        bytes > USER_SLOTS * PAGE - (user_va - USER_BASE)) {
        return false;
    }
    uint64_t start = user_va - USER_BASE;
    uint64_t first_slot = start / PAGE, last_slot = (start + bytes - 1) / PAGE;
    for (uint64_t slot = first_slot; slot <= last_slot; ++slot) {
        uint64_t entry = mm->pt[slot];
        if ((entry & (PRESENT | USER)) != (PRESENT | USER)) { return false; }
        if (write && !(entry & (WRITABLE | COW))) { return false; }
    }
    if (write) {
        for (uint64_t slot = first_slot; slot <= last_slot; ++slot) {
            if ((mm->pt[slot] & COW) && !x86_break_cow_locked(mm, (unsigned)slot, need_shootdown)) { return false; }
        }
    }
    unsigned char *kbytes = kernel_buf;
    size_t done = 0;
    while (done < bytes) {
        uint64_t offset = start + done;
        unsigned slot = (unsigned)(offset / PAGE);
        unsigned page_off = (unsigned)(offset % PAGE);
        size_t chunk = PAGE - page_off;
        if (chunk > bytes - done) { chunk = bytes - done; }
        uint64_t pa = (mm->pt[slot] & FRAME_ADDRESS) + page_off;
        if (write) {
            memcpy((void *)(uintptr_t)pa, kbytes + done, chunk);
        } else {
            memcpy(kbytes + done, (const void *)(uintptr_t)pa, chunk);
        }
        done += chunk;
    }
    return true;
}

bool x86_copy_from_user(struct addr_space *mm, void *dst, uint64_t user_va, size_t bytes)
{
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    bool ok = x86_copy_user_locked(mm, user_va, dst, bytes, false, NULL);
    x86_unlock(vg);
    return ok;
}

bool x86_copy_to_user(struct addr_space *mm, uint64_t user_va, const void *src, size_t bytes)
{
    if (!bytes) { return true; }
    if (!mm || !src) { return false; }
    bool shootdown = false;
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    uint64_t cr3 = (uintptr_t)mm->pml4;
    bool ok = x86_copy_user_locked(mm, user_va, (void *)(uintptr_t)src, bytes, true, &shootdown);
    x86_unlock(vg);
    if (shootdown) { x86_tlb_shootdown(cr3, user_va & ~(uint64_t)(PAGE - 1), (bytes + PAGE - 1) / PAGE + 1); }
    return ok;
}

bool x86_check_user_range(struct addr_space *mm, uint64_t user_va, size_t bytes, bool write)
{
    if (!mm || !bytes || user_va < USER_BASE || user_va - USER_BASE >= USER_SLOTS * PAGE ||
        bytes > USER_SLOTS * PAGE - (user_va - USER_BASE)) {
        return false;
    }
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    uint64_t start = user_va - USER_BASE;
    uint64_t first_slot = start / PAGE, last_slot = (start + bytes - 1) / PAGE;
    bool ok = true;
    for (uint64_t slot = first_slot; slot <= last_slot; ++slot) {
        uint64_t entry = mm->pt[slot];
        if ((entry & (PRESENT | USER)) != (PRESENT | USER) || (write && !(entry & (WRITABLE | COW)))) {
            ok = false;
            break;
        }
    }
    x86_unlock(vg);
    return ok;
}

bool x86_check_user_code(struct addr_space *mm, uint64_t rip)
{
    if (!mm || rip < USER_BASE || rip - USER_BASE >= USER_SLOTS * PAGE) { return false; }
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    uint64_t entry = mm->pt[(rip - USER_BASE) / PAGE];
    bool ok = (entry & (PRESENT | USER)) == (PRESENT | USER) && !(entry & NOEXEC);
    x86_unlock(vg);
    return ok;
}

uint64_t x86_map_user_page_locked(struct addr_space *mm, unsigned slot, uint64_t flags)
{
    uint64_t physical;
    if (slot >= USER_SLOTS || mm->pt[slot] || !x86_pmm_alloc(&physical)) { return 0; }
    page_zero(physical);
    mm->pt[slot] = physical | flags | PRESENT | USER;
    return physical;
}

static int find_free_heap_slots_locked(const struct addr_space *mm, unsigned count, bool need_guard_below)
{
    unsigned start = HEAP_FIRST + (need_guard_below ? 1u : 0u);
    unsigned run = 0;
    for (unsigned s = start; s < HEAP_END; ++s) {
        if (mm->pt[s] || (need_guard_below && mm->pt[s - 1] && !run)) {
            run = 0;
            continue;
        }
        if (++run == count) { return (int)(s - count + 1); }
    }
    return -1;
}

static void unmap_slots_locked(struct addr_space *mm, unsigned first, unsigned count, bool shootdown)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned slot = first + i;
        if (slot < USER_SLOTS) {
            uint64_t entry = mm->pt[slot];
            if (!entry) { continue; }
            uint64_t physical = entry & FRAME_ADDRESS;
            mm->pt[slot] = 0;
            if (shootdown) { x86_tlb_shootdown((uintptr_t)mm->pml4, USER_BASE + (uint64_t)slot * PAGE, 1); }
            if (!shared_frame_locked(physical) && !x86_pmm_free(physical)) { x86_fault(); }
        }
    }
}

static struct vm_region *find_region_locked(struct addr_space *mm, uint64_t base, uint32_t pages)
{
    for (unsigned i = 0; i < VM_REGION_MAX; ++i) {
        if (mm->regions[i].used && mm->regions[i].base == base && (!pages || mm->regions[i].pages == pages)) {
            return &mm->regions[i];
        }
    }
    return NULL;
}

static struct vm_region *alloc_region_locked(struct addr_space *mm)
{
    for (unsigned i = 0; i < VM_REGION_MAX; ++i) {
        if (!mm->regions[i].used) { return &mm->regions[i]; }
    }
    return NULL;
}

int64_t x86_vm_map(
    struct addr_space *mm, uint64_t req_va, uint64_t bytes, uint64_t prot, uint64_t flags,
    const unsigned char *file_data)
{
    if (!bytes || (bytes % PAGE) || bytes > (uint64_t)(HEAP_END - HEAP_FIRST) * PAGE) { return UOS_ERROR; }
    bool jit = (flags & UOS_MAP_JIT) != 0;
    if ((prot & UOS_WRITE) && (prot & UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot & UOS_PROT_EXEC) { return UOS_EACCES; }
    if ((prot & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_PROT_EXEC)) || !(flags & UOS_MAP_ANON) ||
        (flags & ~(uint64_t)(UOS_MAP_PRIVATE | UOS_MAP_SHARED | UOS_MAP_ANON | UOS_MAP_JIT)) ||
        ((flags & UOS_MAP_PRIVATE) && (flags & UOS_MAP_SHARED)) ||
        (jit &&
         ((flags & (UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT)) != (UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT) ||
          (flags & UOS_MAP_SHARED) || prot != (UOS_READ | UOS_WRITE) || bytes > (uint64_t)JIT_MAX_PAGES * PAGE))) {
        return UOS_ERROR;
    }
    unsigned pages = (unsigned)(bytes / PAGE);
    uint64_t pte_flags = (prot & UOS_WRITE ? WRITABLE : 0) | NOEXEC;
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    struct vm_region *reg = alloc_region_locked(mm);
    if (!reg) {
        x86_unlock(vg);
        return UOS_ENOSPC;
    }
    unsigned first;
    if (req_va) {
        if (req_va % PAGE || req_va < USER_BASE + (uint64_t)HEAP_FIRST * PAGE) {
            x86_unlock(vg);
            return UOS_ERROR;
        }
        uint64_t slot64 = (req_va - USER_BASE) / PAGE;
        if (slot64 >= HEAP_END || pages > HEAP_END - (unsigned)slot64) {
            x86_unlock(vg);
            return UOS_ERROR;
        }
        first = (unsigned)slot64;
        for (unsigned i = 0; i < pages; ++i) {
            if (mm->pt[first + i]) {
                x86_unlock(vg);
                return UOS_ENOMEM;
            }
        }
    } else {
        int found = find_free_heap_slots_locked(mm, pages, false);
        if (found < 0) {
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
        first = (unsigned)found;
    }
    for (unsigned i = 0; i < pages; ++i) {
        if (!x86_map_user_page_locked(mm, first + i, pte_flags)) {
            unmap_slots_locked(mm, first, i, false);
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
        if (file_data) {
            memcpy((void *)(uintptr_t)(mm->pt[first + i] & FRAME_ADDRESS), file_data + (size_t)i * PAGE, PAGE);
        }
    }
    uint64_t va = USER_BASE + (uint64_t)first * PAGE;
    uint64_t cr3 = (uintptr_t)mm->pml4;
    bool need_shootdown = mm->refcount > 1;
    *reg = (struct vm_region){
        .base = va,
        .pages = pages,
        .rights = (uint8_t)prot,
        .used = true,
        .jit = jit,
        .shared = (flags & UOS_MAP_SHARED) != 0,
        .file = file_data != NULL};
    x86_unlock(vg);
    if (need_shootdown) { x86_tlb_shootdown(cr3, va, pages); }
    return (int64_t)va;
}

static int64_t unmap_and_free_slots(struct addr_space *mm, uint64_t base, uint64_t bytes, bool exact_zero)
{
    uint64_t pas[HEAP_END - HEAP_FIRST];
    unsigned saved = 0;
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    uint32_t expected_pages = exact_zero ? 0 : (uint32_t)(bytes / PAGE);
    struct vm_region *reg = find_region_locked(mm, base, expected_pages);
    if (!reg) {
        x86_unlock(vg);
        return UOS_ERROR;
    }
    unsigned first = (unsigned)((reg->base - USER_BASE) / PAGE);
    unsigned count = reg->pages;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t entry = mm->pt[first + i];
        mm->pt[first + i] = 0;
        if (entry && saved < sizeof(pas) / sizeof(pas[0])) { pas[saved++] = entry & FRAME_ADDRESS; }
    }
    *reg = (struct vm_region){0};
    uint64_t cr3 = (uintptr_t)mm->pml4;
    x86_unlock(vg);

    x86_tlb_shootdown(cr3, base, count);

    if (saved) {
        struct x86_lock_guard vg2 = x86_lock(&x86_vm_lock);
        for (unsigned i = 0; i < saved; ++i) {
            if (!shared_frame_locked(pas[i]) && !x86_pmm_free(pas[i])) { x86_fault(); }
        }
        x86_unlock(vg2);
    }
    return 0;
}

int64_t x86_vm_unmap_region(struct addr_space *mm, uint64_t base, uint64_t bytes, bool exact_zero)
{
    if (!base || (base % PAGE)) { return UOS_ERROR; }
    if (!exact_zero && (!bytes || (bytes % PAGE))) { return UOS_ERROR; }
    return unmap_and_free_slots(mm, base, bytes, exact_zero);
}

int64_t x86_vm_resize_region(struct addr_space *mm, uint64_t base, uint64_t new_pages)
{
    if (!base || (base % PAGE) || !new_pages || new_pages > 16) { return UOS_ERROR; }
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    struct vm_region *reg = find_region_locked(mm, base, 0);
    if (!reg || reg->jit || reg->file || (reg->rights & UOS_PROT_EXEC)) {
        x86_unlock(vg);
        return UOS_ERROR;
    }
    if (new_pages == reg->pages) {
        x86_unlock(vg);
        return 0;
    }
    unsigned first = (unsigned)((reg->base - USER_BASE) / PAGE);
    uint64_t cr3 = (uintptr_t)mm->pml4;
    if (new_pages < reg->pages) {
        uint64_t removed_va = reg->base + new_pages * PAGE;
        unsigned count = reg->pages - (unsigned)new_pages;
        unmap_slots_locked(mm, first + (unsigned)new_pages, count, false);
        reg->pages = (uint32_t)new_pages;
        x86_unlock(vg);
        x86_tlb_shootdown(cr3, removed_va, count);
        return 0;
    }
    unsigned add = (unsigned)new_pages - reg->pages;
    if (first + (unsigned)new_pages > HEAP_END) {
        x86_unlock(vg);
        return UOS_ENOMEM;
    }
    for (unsigned i = reg->pages; i < new_pages; ++i) {
        if (mm->pt[first + i]) {
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
    }
    uint64_t pte_flags = (reg->rights & UOS_WRITE ? WRITABLE : 0) | NOEXEC;
    for (unsigned i = reg->pages; i < new_pages; ++i) {
        if (!x86_map_user_page_locked(mm, first + i, pte_flags)) {
            unmap_slots_locked(mm, first + reg->pages, i - reg->pages, false);
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
    }
    uint64_t added_va = reg->base + (uint64_t)reg->pages * PAGE;
    bool need_shootdown = mm->refcount > 1;
    reg->pages = (uint32_t)new_pages;
    x86_unlock(vg);
    if (need_shootdown) { x86_tlb_shootdown(cr3, added_va, add); }
    return 0;
}

int64_t x86_vm_protect_region(struct addr_space *mm, uint64_t base, uint64_t bytes, uint64_t prot)
{
    if (!base || (base % PAGE) || !bytes || (bytes % PAGE)) { return UOS_ERROR; }
    if ((prot & UOS_WRITE) && (prot & UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot & ~(uint64_t)(UOS_READ | UOS_WRITE | UOS_PROT_EXEC)) { return UOS_ERROR; }
    unsigned pages = (unsigned)(bytes / PAGE);
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    struct vm_region *reg = find_region_locked(mm, base, pages);
    if (!reg) {
        /* Also allow sub-range if contained inside a non-JIT mapped region. */
        for (unsigned i = 0; i < VM_REGION_MAX; ++i) {
            struct vm_region *r = &mm->regions[i];
            if (!r->used || r->jit) { continue; }
            uint64_t end = r->base + (uint64_t)r->pages * PAGE;
            if (base >= r->base && base + bytes <= end) {
                reg = r;
                break;
            }
        }
    }
    if (!reg) {
        x86_unlock(vg);
        return (prot == (UOS_READ | UOS_PROT_EXEC)) ? UOS_EACCES : UOS_ERROR;
    }
    if (reg->file && (prot & UOS_WRITE)) {
        x86_unlock(vg);
        return UOS_EACCES;
    }
    if (prot == (UOS_READ | UOS_PROT_EXEC)) {
        if (!reg->jit || reg->base != base || reg->pages != pages || reg->rights != (UOS_READ | UOS_WRITE)) {
            x86_unlock(vg);
            return UOS_EACCES;
        }
    } else if (reg->jit || (prot & UOS_PROT_EXEC)) {
        x86_unlock(vg);
        return UOS_EACCES;
    }
    unsigned first = (unsigned)((base - USER_BASE) / PAGE);
    for (unsigned i = 0; i < pages; ++i) {
        unsigned slot = first + i;
        uint64_t entry = mm->pt[slot];
        if ((entry & (PRESENT | USER)) != (PRESENT | USER)) {
            x86_unlock(vg);
            return reg->jit ? UOS_EFAULT : UOS_ERROR;
        }
        if (((prot & UOS_WRITE) || reg->jit) && (entry & COW)) {
            if (!x86_break_cow_locked(mm, slot, NULL)) {
                x86_unlock(vg);
                return UOS_ENOMEM;
            }
            entry = mm->pt[slot];
        }
        entry &= ~(uint64_t)(WRITABLE | COW | NOEXEC);
        if (prot & UOS_WRITE) { entry |= WRITABLE; }
        if (!(prot & UOS_PROT_EXEC)) { entry |= NOEXEC; }
        mm->pt[slot] = entry;
    }
    reg->rights = (uint8_t)prot;
    uint64_t cr3 = (uintptr_t)mm->pml4;
    x86_unlock(vg);
    x86_tlb_shootdown(cr3, base, pages);
    return 0;
}

struct elf_module {
    unsigned char *image;
    size_t bytes;
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
};
enum { ELF_LIBRARY_LIMIT = 8, LIB_FIRST = 128 };
struct elf_link {
    struct addr_space *mm;
    struct elf_module application, libraries[ELF_LIBRARY_LIMIT];
    const char *names[ELF_LIBRARY_LIMIT];
    bool visiting[ELF_LIBRARY_LIMIT];
    unsigned count;
    uint64_t next;
};
static bool elf_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool read_elf(const char *name, struct elf_module *module)
{
    bool data =
        name[0] == '/' && name[1] == 'd' && name[2] == 'a' && name[3] == 't' && name[4] == 'a' && name[5] == '/';
    if (data) {
        name += 5;
    } else if (name[0] == '/' && name[1] == 'b' && name[2] == 'o' && name[3] == 'o' && name[4] == 't' &&
               name[5] == '/') {
        name += 5;
    }
    struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
    struct fat32_file file;
    uint64_t bytes;
    if (data) {
        bool directory;
        if (!x86_data_v7.inode_count || x86_v7_failed ||
            ourfs_v7_stat(&x86_data_v7, name, &directory, &bytes) != FS_OK || directory) {
            x86_unlock(fg);
            return false;
        }
    } else {
        if (fat32_open(&x86_boot_volume, name, &file) != FS_OK) {
            x86_unlock(fg);
            return false;
        }
        bytes = file.entry.size;
    }
    if (!bytes || bytes > 262144) {
        x86_unlock(fg);
        return false;
    }
    unsigned char *elf = x86_kheap_alloc((size_t)bytes);
    if (!elf) {
        x86_unlock(fg);
        return false;
    }
    size_t size = 0;
    enum fs_result result = data ? ourfs_v7_read(&x86_data_v7, name, 0, elf, (size_t)bytes, &size)
                                 : fat32_file_read(&file, 0, elf, (size_t)bytes, &size);
    x86_unlock(fg);
    module->image = elf;
    module->bytes = size;
    return result == FS_OK && size == bytes;
}

static bool load_dependencies(struct elf_link *link, const struct elf_module *parent)
{
    for (unsigned i = 0; i < parent->dynamic.needed_count; ++i) {
        const char *name = app_elf_string(parent->image, &parent->plan, &parent->dynamic, parent->dynamic.needed[i]);
        if (!name || !*name || elf_same(name, ".") || elf_same(name, "..")) { return false; }
        const char *c = name;
        for (; *c; ++c) {
            if (c - name == 48) { return false; }
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' ||
                  *c == '_' || *c == '-')) {
                return false;
            }
        }
        unsigned index = 0;
        while (index < link->count && !elf_same(link->names[index], name)) { ++index; }
        if (index < link->count) {
            if (link->visiting[index]) { return false; }
            continue;
        }
        if (index == ELF_LIBRARY_LIMIT || link->next >= (USER_BASE + (uint64_t)HEAP_FIRST * PAGE)) { return false; }
        ++link->count;
        link->names[index] = name;
        link->visiting[index] = true;
        char path[64] = "/lib/";
        memcpy(path + 5, name, (size_t)(c - name) + 1);
        struct elf_module *lib = &link->libraries[index];
        if (!read_elf(path, lib) ||
            app_elf_plan_at(lib->image, lib->bytes, link->next, true, &lib->plan) != APP_ELF_OK ||
            lib->plan.end > (USER_BASE + (uint64_t)HEAP_FIRST * PAGE) || !lib->plan.dynamic_bytes ||
            !app_elf_dynamic(lib->image, &lib->plan, &lib->dynamic)) {
            return false;
        }
        link->next = (lib->plan.end + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        if (!load_dependencies(link, lib)) { return false; }
        link->visiting[index] = false;
    }
    return true;
}

static bool map_elf(struct addr_space *mm, const struct elf_module *module)
{
    for (unsigned i = 0; i < module->plan.count; ++i) {
        const struct app_segment *s = &module->plan.segments[i];
        uint64_t flags = (s->flags & APP_PF_W ? WRITABLE : 0) | (s->flags & APP_PF_X ? 0 : NOEXEC);
        unsigned slot = (unsigned)((s->vaddr - USER_BASE) / PAGE);
        for (uint64_t offset = 0; offset < s->memsz; offset += PAGE, ++slot) {
            uint64_t physical = x86_map_user_page_locked(mm, slot, flags);
            if (!physical) { return false; }
            if (offset < s->filesz) {
                size_t remaining = s->filesz - offset;
                memcpy(
                    (void *)(uintptr_t)physical, module->image + s->offset + offset,
                    remaining < PAGE ? remaining : PAGE);
            }
        }
    }
    return true;
}
static bool resolve_elf(void *context, const char *name, uint64_t *value)
{
    const struct elf_link *link = context;
    for (unsigned i = 0; i < link->count; ++i) {
        const struct elf_module *lib = &link->libraries[i];
        if (app_elf_symbol(lib->image, &lib->plan, &lib->dynamic, name, value)) { return true; }
    }
    return false;
}
static bool store_elf(void *context, uint64_t address, uint64_t value)
{
    struct elf_link *link = context;
    if (value &&
        (value < USER_BASE || value >= USER_BASE + (uint64_t)HEAP_FIRST * PAGE ||
         !(link->mm->pt[(value - USER_BASE) / PAGE] & PRESENT))) {
        return false;
    }
    return x86_copy_user_locked(link->mm, address, &value, sizeof(value), true, NULL);
}

/* Hardware entropy is optional on the legacy Multiboot reference CPU.
 * Leave the documented fixed layout in place if RDRAND is unavailable or
 * exhausts its bounded retries. */
static bool image_entropy(uint64_t *value)
{
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (!(ecx & (1u << 30))) { return false; }
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        unsigned char ready;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(*value), "=qm"(ready)::"cc");
        if (ready) { return true; }
    }
    return false;
}

static bool randomize_image(struct elf_module *module, uint64_t limit)
{
    if (!app_elf_pie(module->image, module->bytes) || module->plan.end > limit) { return module->plan.end <= limit; }
    uint64_t entropy;
    if (!image_entropy(&entropy)) { return true; }
    uint64_t choices = (limit - module->plan.end) / PAGE + 1;
    uint64_t bias = module->plan.bias + (entropy % choices) * PAGE;
    return app_elf_plan_at(module->image, module->bytes, bias, false, &module->plan) == APP_ELF_OK &&
        app_elf_dynamic(module->image, &module->plan, &module->dynamic);
}

static bool randomize_libraries(struct elf_link *link, uint64_t limit)
{
    uint64_t entropy;
    if (!link->count || !image_entropy(&entropy)) { return true; }
    uint64_t offset = (entropy % ((limit - link->next) / PAGE + 1)) * PAGE;
    for (unsigned i = 0; i < link->count; ++i) {
        struct elf_module *lib = &link->libraries[i];
        if (app_elf_plan_at(lib->image, lib->bytes, lib->plan.bias + offset, true, &lib->plan) != APP_ELF_OK ||
            !app_elf_dynamic(lib->image, &lib->plan, &lib->dynamic)) {
            return false;
        }
    }
    return true;
}
bool x86_load_user(
    struct addr_space *mm, const struct app_args *args, struct app_args *args_out, struct exception_frame *frame)
{
    if (!mm || !app_args_valid(args)) { return false; }
    struct elf_link *link = x86_kheap_alloc(sizeof(*link));
    if (!link) { return false; }
    memset(link, 0, sizeof(*link));
    link->mm = mm;
    link->next = USER_BASE + (uint64_t)LIB_FIRST * PAGE;
    struct elf_module *exe = &link->application;
    bool ok = read_elf(args->bytes, exe) && app_elf_plan(exe->image, exe->bytes, &exe->plan) == APP_ELF_OK &&
        !exe->plan.interpreter_bytes && app_elf_dynamic(exe->image, &exe->plan, &exe->dynamic);
    uint64_t limit = USER_BASE + (uint64_t)HEAP_FIRST * PAGE;
    if (ok && exe->dynamic.needed_count) {
        ok = load_dependencies(link, exe) && randomize_libraries(link, limit);
        limit = USER_BASE + (uint64_t)LIB_FIRST * PAGE;
    }
    ok = ok && randomize_image(exe, limit);
    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    if (ok) { ok = map_elf(mm, exe); }
    for (unsigned i = 0; ok && i < link->count; ++i) { ok = map_elf(mm, &link->libraries[i]); }
    for (unsigned i = 0; ok && i < link->count; ++i) {
        struct elf_module *lib = &link->libraries[i];
        ok = app_elf_relocate(lib->image, &lib->plan, &lib->dynamic, resolve_elf, store_elf, link);
    }
    ok = ok && app_elf_relocate(exe->image, &exe->plan, &exe->dynamic, resolve_elf, store_elf, link);
    for (unsigned i = STACK_FIRST; ok && i < USER_SLOTS; ++i) {
        ok = x86_map_user_page_locked(mm, i, WRITABLE | NOEXEC) != 0;
    }
    x86_unlock(vg);
    uint64_t entry = exe->plan.entry;
    if (ok) {
        struct sha256 hash;
        sha256_init(&hash);
        sha256_update(&hash, exe->image, exe->bytes);
        sha256_final(&hash, mm->image_sha256);
    }
    for (unsigned i = 0; i < link->count; ++i) {
        if (link->libraries[i].image && !x86_kheap_free(link->libraries[i].image)) { x86_fault(); }
    }
    if (exe->image && !x86_kheap_free(exe->image)) { x86_fault(); }
    if (!x86_kheap_free(link)) { x86_fault(); }
    if (!ok) { return false; }
    *args_out = *args;
    *frame = (struct exception_frame){
        .rip = entry, .cs = 0x23, .rflags = 0x202, .rsp = USER_BASE + (uint64_t)USER_SLOTS * PAGE, .ss = 0x1b};
    return true;
}

void x86_wakeup_idle_cpu_locked(unsigned mask)
{
    struct cpu_local *self = x86_this_cpu();
    unsigned count = x86_cpu_count();
    /* Prefer waking an idle AP first so children spread across cores immediately. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned slot = 0; slot < count; ++slot) {
            if (slot == self->slot) { continue; }
            if (pass == 0 && slot == 0) { continue; }
            if (!(mask & (1u << slot))) { continue; }
            struct cpu_local *c = x86_cpu_by_slot(slot);
            if (c && c->online && !c->active) {
                x86_resched_cpu(slot);
                return;
            }
        }
    }
}

struct process *x86_deadline_next_locked(unsigned cpu_slot, uint64_t now)
{
    struct process *best = NULL;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *p = &x86_processes[i];
        if (p->state != PROC_RUNNABLE || !p->edf.period || p->edf.cpu != cpu_slot) { continue; }
        edf_refresh(&p->edf, now, true);
        if (p->cancel_pending || (p->deadline_tick && x86_now_ticks() >= p->deadline_tick)) { return p; }
        if (!p->edf.closed && p->edf.remaining && (!best || p->edf.deadline < best->edf.deadline)) { best = p; }
    }
    return best;
}

struct process *x86_pick_next_locked(unsigned cpu_slot)
{
    uint64_t now = x86_now_ticks() * 10000;
    struct run_queue queue = {.online = 1u << cpu_slot};
    struct run_link links[PROCESS_SLOTS] = {0};
    unsigned start = (x86_rr_cursor[cpu_slot] + 1) % PROCESS_SLOTS;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        unsigned idx = (start + i) % PROCESS_SLOTS;
        struct process *p = &x86_processes[idx];
        if (p->state != PROC_RUNNABLE || !(p->affinity & (1u << cpu_slot))) { continue; }
        uint64_t deadline = 0;
        if (p->edf.period) {
            if (p->edf.cpu != cpu_slot) { continue; }
            edf_refresh(&p->edf, now, true);
            if (p->cancel_pending || (p->deadline_tick && x86_now_ticks() >= p->deadline_tick)) { return p; }
            if (p->edf.closed || !p->edf.remaining) { continue; }
            deadline = p->edf.deadline;
        }
        run_queue_push_policy(&queue, &links[idx], idx, cpu_slot, p->affinity, x86_quantum(p), false, deadline);
    }
    unsigned slots[RUN_QUEUE_CPUS], stolen;
    if (!(run_queue_select(&queue, slots, &stolen) & (1u << cpu_slot))) { return NULL; }
    x86_rr_cursor[cpu_slot] = slots[cpu_slot];
    return &x86_processes[slots[cpu_slot]];
}

bool x86_switch_to_next_in_trap(struct exception_frame *frame)
{
    struct cpu_local *cpu = x86_this_cpu();
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    struct process *next = x86_pick_next_locked(cpu->slot);
    if (!next) {
        x86_unlock(sg);
        return false;
    }
    next->state = PROC_RUNNING;
    next->last_cpu = cpu->slot;
    next->visited_mask |= 1u << cpu->slot;
    next->slice_left = x86_quantum(next);
    cpu->active = next;
    *frame = next->frame;
    __asm__ volatile("fxrstor64 %0" ::"m"(next->fpu) : "memory");
    x86_load_mm_cr3(next->mm);
    x86_wrmsr(0xc0000100, next->fs_base);
    x86_unlock(sg);
    return true;
}

void x86_park_current_locked(
    struct process *p, struct exception_frame *frame, enum wait_kind wait, struct x86_lock_guard guard, bool *switched)
{
    struct cpu_local *cpu = x86_this_cpu();
    p->state = PROC_BLOCKED;
    p->wait_kind = wait;
    p->frame = *frame;
    __asm__ volatile("fxsave64 %0" : "=m"(p->fpu)::"memory");
    cpu->active = NULL;
    x86_load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100, 0);
    x86_unlock(guard);
    if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    *switched = true;
}

static void close_process_net(struct process *p)
{
    struct x86_lock_guard ng = x86_lock(&x86_net_lock);
    udp_close_owner((uintptr_t)p);
    tcp_close_owner((uintptr_t)p, x86_now_ms());
    x86_unlock(ng);
}

static void close_process_files(struct process *p)
{
    struct x86_lock_guard guard = x86_lock(&x86_fs_lock);
    record_release(&x86_file_records, (uintptr_t)p, 0);
    for (unsigned i = 0; i < DATA_HANDLES; ++i) {
        unsigned inode = p->files[i].used ? p->files[i].record_inode : 0;
        if (inode) { --x86_record_open_refs[inode]; }
    }
    x86_unlock(guard);
    for (unsigned i = 0; i < DATA_HANDLES; ++i) {
        if (p->files[i].buf) {
            (void)x86_kheap_free(p->files[i].buf);
            p->files[i].buf = NULL;
        }
        p->files[i].used = false;
        p->files[i].path[0] = 0;
    }
}

static void finish_pipeline_stage(struct process *p, unsigned status);

static void pi_cleanup_locked(struct process *p)
{
    for (unsigned i = 0; i < PI_MUTEX_LIMIT; ++i) {
        if (x86_pi_locks[i].owner != p) { continue; }
        x86_pi_locks[i].owner = NULL;
        x86_pi_locks[i].died = true;
        struct process *waiter = NULL;
        for (unsigned j = 0; j < PROCESS_SLOTS; ++j) {
            if (x86_processes[j].state == PROC_BLOCKED && x86_processes[j].wait_kind == WAIT_PI &&
                x86_processes[j].wait_pid == i) {
                waiter = &x86_processes[j];
                break;
            }
        }
        if (waiter) {
            x86_pi_locks[i].owner = waiter;
            x86_pi_locks[i].died = false;
            waiter->wait_kind = WAIT_NONE;
            waiter->wait_pid = 0;
            waiter->frame.rax = (uint64_t)UOS_EOWNERDEAD;
            waiter->state = PROC_RUNNABLE;
            x86_wakeup_idle_cpu_locked(waiter->affinity);
        } else {
            x86_pi_locks[i].mm = NULL;
            x86_pi_locks[i].address = 0;
            x86_pi_locks[i].died = false;
        }
    }
}

enum fs_result x86_data_sync(void);
void x86_stop_all_timers(void) { x86_lapic[0x320 / 4] = 1u << 16 | X86_TIMER_VECTOR; }

static _Noreturn void shutdown_halt(void)
{
    platform_shutdown(x86_console_print, x86_ops.shutdown, NULL);
    for (;;) { __asm__ volatile("cli; hlt"); }
}

static void notify_parent_locked(struct process *p)
{
    struct process *parent = x86_find_process_locked(p->parent_pid);
    if (!parent || parent->state != PROC_BLOCKED) { return; }
    bool legacy = parent->wait_pid == p->pid && parent->wait_kind == (p->is_thread ? WAIT_THREAD : WAIT_CHILD);
    bool posix =
        parent->wait_kind == WAIT_POSIX_CHILD && !p->is_thread && (!parent->wait_pid || parent->wait_pid == p->pid);
    if (!legacy && !posix) { return; }
    /* POSIX wait restarts in the parent to copy status before reaping. */
    if (legacy) {
        parent->frame.rax = p->exit_status;
        memset(p, 0, sizeof(*p));
    }
    parent->wait_kind = WAIT_NONE;
    parent->wait_pid = 0;
    parent->state = PROC_RUNNABLE;
    x86_wakeup_idle_cpu_locked(parent->affinity);
}

static void namespace_close_locked(struct process *root)
{
    unsigned mask = 1u << (unsigned)(root - x86_processes);
    root->namespace_closing = true;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *peer = &x86_processes[i];
        if (peer == root || !(peer->namespace_mask & mask) || peer->state == PROC_FREE || peer->state == PROC_ZOMBIE) {
            continue;
        }
        peer->cancel_pending = true;
        if (peer->state == PROC_RUNNING) {
            x86_resched_cpu(peer->last_cpu);
        } else if (peer->state == PROC_BLOCKED && peer->wait_kind == WAIT_PI) {
            peer->wait_kind = WAIT_NONE;
            peer->wait_pid = 0;
            peer->frame.rax = (uint64_t)UOS_EINTR;
            peer->state = PROC_RUNNABLE;
        }
        x86_wakeup_idle_cpu_locked(peer->affinity);
    }
}

static void reap_namespaces_locked(void)
{
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *root = &x86_processes[i];
        if (!root->namespace_closing || root->state != PROC_ZOMBIE) { continue; }
        unsigned mask = 1u << i;
        bool busy = false;
        for (unsigned j = 0; j < PROCESS_SLOTS; ++j) {
            const struct process *peer = &x86_processes[j];
            if ((peer->namespace_mask & mask) && peer->state != PROC_FREE && peer->state != PROC_ZOMBIE) {
                busy = true;
                break;
            }
        }
        if (busy) { continue; }
        for (unsigned j = 0; j < PROCESS_SLOTS; ++j) {
            struct process *peer = &x86_processes[j];
            if (j != i && (peer->namespace_mask & mask) && peer->state == PROC_ZOMBIE) {
                memset(peer, 0, sizeof(*peer));
            }
        }
        root->namespace_closing = false;
        notify_parent_locked(root);
    }
}

void x86_terminate_current(struct exception_frame *frame, unsigned status, unsigned signal)
{
    struct cpu_local *cpu = x86_this_cpu();
    struct process *p = cpu->active;
    if (!p) { x86_fault(); }
    struct addr_space *mm = p->mm;
    uint64_t stack_va = p->thread_stack_base;
    uint32_t stack_pages = p->thread_stack_pages;
    bool root_process = !p->parent_pid && !p->is_thread;

    /* Detach CPU and user address space before freeing or zombifying. */
    (void)x86_irq_save();
    p->mm = NULL;
    cpu->active = NULL;
    x86_load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100, 0);
    __asm__ volatile("sti" ::: "memory");

    close_process_net(p);
    if (p->stream_output) {
        /* Only the last stage supplies this handle. Completion owns it after all stages exit. */
        struct data_handle *file = &p->files[p->stream_output - 1];
        x86_pipeline.output = *file;
        *file = (struct data_handle){0};
    }
    close_process_files(p);
    if (p->is_thread && stack_va && mm) {
        (void)unmap_and_free_slots(mm, stack_va, (uint64_t)stack_pages * PAGE, false);
    }
    x86_mm_release(mm);

    if (root_process) {
        if (status) { x86_fault_msg("FAIL: x86_64 EL0 program\n"); }
        if (!x86_shell_running) {
            x86_console_print("PASS: x86_64 Ring 3 SYSCALL/SYSRET and supervisor-pointer rejection.\n");
            x86_shell_running = true;
            memset(p, 0, sizeof(*p));
            memcpy(p->fpu, x86_fpu_default, sizeof(x86_fpu_default));
            struct addr_space *shell_mm = x86_mm_alloc_new();
            struct app_args args;
            if (!shell_mm || !app_args_parse("/SHELL.ELF", &args) ||
                !x86_load_user(shell_mm, &args, &p->args, &p->frame)) {
                x86_fault();
            }
            p->mm = shell_mm;
            p->pid = __atomic_fetch_add(&x86_next_pid, 1, __ATOMIC_RELAXED);
            p->affinity = p->cpuset = x86_cpu_online_mask();
            p->state = PROC_RUNNING;
            p->last_cpu = cpu->slot;
            p->visited_mask = 1u << cpu->slot;
            p->slice_left = x86_quantum(p);
            cpu->active = p;
            *frame = p->frame;
            __asm__ volatile("fxrstor64 %0" ::"m"(p->fpu) : "memory");
            x86_load_mm_cr3(p->mm);
            return;
        }
        memset(p, 0, sizeof(*p));
        /* Wait briefly until secondary CPUs are completely idle before cleanup verification. */
        unsigned count = x86_cpu_count();
        for (unsigned wait = 0; wait < 1000000; ++wait) {
            bool busy = false;
            for (unsigned s = 0; s < count; ++s) {
                struct cpu_local *c = x86_cpu_by_slot(s);
                if (c && __atomic_load_n(&c->active, __ATOMIC_ACQUIRE)) {
                    busy = true;
                    break;
                }
            }
            if (!busy) { break; }
            __asm__ volatile("pause");
        }
        x86_stop_all_timers();
        struct x86_lock_guard ng = x86_lock(&x86_net_lock);
        x86_virtio_net_stop();
        x86_unlock(ng);
        struct x86_lock_guard fg = x86_lock(&x86_fs_lock);
        enum fs_result synced = x86_data_sync();
        x86_unlock(fg);
        if (x86_pmm_free_pages() != x86_free_pages || !x86_kheap_check() || synced != FS_OK) { x86_fault(); }
        x86_console_print("PASS: x86_64 interactive shell exited cleanly.\n");
        shutdown_halt();
    }

    if (p->pipe_stage) {
        finish_pipeline_stage(p, status);
        if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
        return;
    }

    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    pi_cleanup_locked(p);
    p->exit_status = status;
    p->faulted = signal == UOS_SIGSEGV;
    p->stop_signal = signal;
    p->state = PROC_ZOMBIE;
    if (p->namespace_root) {
        namespace_close_locked(p);
    } else {
        notify_parent_locked(p);
    }
    reap_namespaces_locked();
    x86_unlock(sg);
    if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
}

_Noreturn void x86_cpu_idle(void)
{
    struct cpu_local *cpu = x86_this_cpu();
    for (;;) {
        (void)x86_irq_save();
        struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
        struct process *next = x86_pick_next_locked(cpu->slot);
        if (next) {
            next->state = PROC_RUNNING;
            next->last_cpu = cpu->slot;
            next->visited_mask |= 1u << cpu->slot;
            next->slice_left = x86_quantum(next);
            cpu->active = next;
            struct exception_frame *slot = (struct exception_frame *)(cpu->kernel_rsp - sizeof(struct exception_frame));
            *slot = next->frame;
            __asm__ volatile("fxrstor64 %0" ::"m"(next->fpu) : "memory");
            x86_load_mm_cr3(next->mm);
            x86_wrmsr(0xc0000100, next->fs_base);
            x86_unlock(sg);
            x86_switch_to_frame(slot);
        }
        x86_unlock(sg);
        if (cpu->is_bsp) {
            __asm__ volatile("sti" ::: "memory");
            x86_poll_net();
            __asm__ volatile("cli" ::: "memory");
        }
        __asm__ volatile("sti; hlt; cli" ::: "memory");
    }
}

static struct process *alloc_process_slot_locked(void)
{
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        if (x86_processes[i].state == PROC_FREE) { return &x86_processes[i]; }
    }
    return NULL;
}

int64_t x86_start_child(struct process *active, const struct exception_frame *frame, bool fork, bool new_namespace)
{
    if (active->pipe_stage) { return UOS_EBUSY; }
    struct addr_space *child_mm = x86_mm_alloc_new();
    if (!child_mm) { return UOS_ENOSPC; }
    struct exception_frame child_frame = *frame;
    struct app_args child_args = active->args;
    uint64_t deadline = 0;

    if (fork) {
        struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
        child_mm->regions[0].used = false;
        memcpy(child_mm->regions, active->mm->regions, sizeof(child_mm->regions));
        memcpy(child_mm->image_sha256, active->mm->image_sha256, sizeof(child_mm->image_sha256));
        bool downgraded = false;
        for (unsigned i = 0; i < USER_SLOTS; ++i) {
            uint64_t entry = active->mm->pt[i];
            bool shared = false;
            uint64_t va = USER_BASE + (uint64_t)i * PAGE;
            for (unsigned j = 0; (entry & WRITABLE) && j < VM_REGION_MAX; ++j) {
                const struct vm_region *region = &active->mm->regions[j];
                if (region->used && region->shared && va >= region->base &&
                    va - region->base < (uint64_t)region->pages * PAGE) {
                    shared = true;
                    break;
                }
            }
            if ((entry & WRITABLE) && !shared) {
                active->mm->pt[i] = entry = (entry & ~(uint64_t)WRITABLE) | COW;
                downgraded = true;
            }
            child_mm->pt[i] = entry;
        }
        uint64_t active_cr3 = (uintptr_t)active->mm->pml4;
        x86_unlock(vg);
        if (downgraded) { x86_tlb_shootdown(active_cr3, USER_BASE, USER_SLOTS); }
        child_frame.rax = 0;
    } else {
        if (!frame->rsi || frame->rsi > UOS_SPAWN_TIMEOUT_MAX || frame->rdx ||
            (frame->rax == UOS_SYS_SPAWN_EX && (frame->r10 & ~UOS_SPAWN_TERMINAL_IDLE))) {
            x86_mm_release(child_mm);
            return UOS_ERROR;
        }
        struct app_args args;
        if (!x86_copy_from_user(active->mm, &args, frame->rdi, sizeof(args))) {
            x86_mm_release(child_mm);
            return UOS_EFAULT;
        }
        if (!x86_load_user(child_mm, &args, &child_args, &child_frame)) {
            x86_mm_release(child_mm);
            return UOS_ENOENT;
        }
        deadline = x86_now_ticks() + frame->rsi * 100ULL;
    }

    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    struct process *child = alloc_process_slot_locked();
    if (!child || !namespace_open(active)) {
        x86_unlock(sg);
        x86_mm_release(child_mm);
        return UOS_ENOSPC;
    }
    memset(child, 0, sizeof(*child));
    if (fork) {
        __asm__ volatile("fxsave64 %0" : "=m"(active->fpu)::"memory");
        memcpy(child->fpu, active->fpu, sizeof(child->fpu));
    } else {
        memcpy(child->fpu, x86_fpu_default, sizeof(x86_fpu_default));
    }
    child->frame = child_frame;
    child->mm = child_mm;
    child->args = child_args;
    if (fork) {
        bool file_oom = false;
        unsigned copied = 0;
        for (unsigned i = 0; i < DATA_HANDLES; ++i) {
            if (!active->files[i].used) { continue; }
            child->files[i] = active->files[i];
            if (active->files[i].buf) {
                child->files[i].buf = x86_kheap_alloc(active->files[i].capacity);
                if (!child->files[i].buf) {
                    child->files[i].used = false;
                    file_oom = true;
                    break;
                }
                memcpy(child->files[i].buf, active->files[i].buf, active->files[i].size);
            }
            copied = i + 1;
            if (child->files[i].record_inode) {
                struct x86_lock_guard files = x86_lock(&x86_fs_lock);
                ++x86_record_open_refs[child->files[i].record_inode];
                x86_unlock(files);
            }
        }
        if (file_oom) {
            for (unsigned i = 0; i < copied; ++i) {
                if (!child->files[i].used) { continue; }
                if (child->files[i].record_inode) {
                    struct x86_lock_guard files = x86_lock(&x86_fs_lock);
                    --x86_record_open_refs[child->files[i].record_inode];
                    x86_unlock(files);
                }
                if (child->files[i].buf) { (void)x86_kheap_free(child->files[i].buf); }
            }
            memset(child, 0, sizeof(*child));
            x86_unlock(sg);
            x86_mm_release(child_mm);
            return UOS_ENOMEM;
        }
    }
    child->pid = __atomic_fetch_add(&x86_next_pid, 1, __ATOMIC_RELAXED);
    child->parent_pid = active->pid;
    child->policy = active->policy;
    namespace_inherit(active, child, new_namespace);
    child->fs_base = fork ? active->fs_base : 0;
    child->deadline_tick = deadline;
    child->affinity = active->affinity;
    child->cpuset = active->cpuset;
    child->quantum_ticks = x86_quantum(active);
    child->state = PROC_RUNNABLE;
    uint64_t child_pid = child->parent_view_pid;
    x86_wakeup_idle_cpu_locked(child->affinity);
    x86_unlock(sg);
    return (int64_t)child_pid;
}

int64_t x86_create_thread(struct process *active, const struct exception_frame *frame)
{
    if (active->pipe_stage) { return UOS_EBUSY; }
    uint64_t entry = frame->rdi, arg = frame->rsi, tls = frame->rdx, ret_stub = frame->r10;
    if (!entry || !ret_stub || !x86_check_user_code(active->mm, entry) || !x86_check_user_code(active->mm, ret_stub)) {
        return UOS_EFAULT;
    }

    struct x86_lock_guard vg = x86_lock(&x86_vm_lock);
    struct vm_region *reg = alloc_region_locked(active->mm);
    if (!reg) {
        x86_unlock(vg);
        return UOS_ENOSPC;
    }
    int first = find_free_heap_slots_locked(active->mm, UOS_THREAD_STACK_PAGES, true);
    if (first < 0) {
        x86_unlock(vg);
        return UOS_ENOMEM;
    }
    for (unsigned i = 0; i < UOS_THREAD_STACK_PAGES; ++i) {
        if (!x86_map_user_page_locked(active->mm, (unsigned)first + i, WRITABLE | NOEXEC)) {
            unmap_slots_locked(active->mm, (unsigned)first, i, false);
            x86_unlock(vg);
            return UOS_ENOMEM;
        }
    }
    uint64_t stack_base = USER_BASE + (uint64_t)first * PAGE;
    uint64_t stack_top = stack_base + (uint64_t)UOS_THREAD_STACK_PAGES * PAGE;
    uint64_t initial_rsp = stack_top - 8;
    *reg = (struct vm_region){
        .base = stack_base, .pages = UOS_THREAD_STACK_PAGES, .rights = UOS_READ | UOS_WRITE, .used = true};
    if (!x86_copy_user_locked(active->mm, initial_rsp, &ret_stub, sizeof(ret_stub), true, NULL)) {
        unmap_slots_locked(active->mm, (unsigned)first, UOS_THREAD_STACK_PAGES, false);
        reg->used = false;
        x86_unlock(vg);
        return UOS_EFAULT;
    }
    ++active->mm->refcount;
    uint64_t active_cr3 = (uintptr_t)active->mm->pml4;
    x86_unlock(vg);
    x86_tlb_shootdown(active_cr3, stack_base, UOS_THREAD_STACK_PAGES);

    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    struct process *t = alloc_process_slot_locked();
    if (!t || !namespace_open(active)) {
        x86_unlock(sg);
        (void)unmap_and_free_slots(active->mm, stack_base, (uint64_t)UOS_THREAD_STACK_PAGES * PAGE, false);
        x86_mm_release(active->mm);
        return UOS_ENOSPC;
    }
    memset(t, 0, sizeof(*t));
    memcpy(t->fpu, x86_fpu_default, sizeof(x86_fpu_default));
    t->mm = active->mm;
    t->args = active->args;
    t->pid = __atomic_fetch_add(&x86_next_pid, 1, __ATOMIC_RELAXED);
    t->parent_pid = active->pid;
    t->policy = active->policy;
    namespace_inherit(active, t, false);
    t->fs_base = tls;
    t->thread_stack_base = stack_base;
    t->thread_stack_pages = UOS_THREAD_STACK_PAGES;
    t->is_thread = true;
    t->affinity = active->affinity;
    t->cpuset = active->cpuset;
    t->quantum_ticks = x86_quantum(active);
    t->state = PROC_RUNNABLE;
    t->frame =
        (struct exception_frame){.rdi = arg, .rip = entry, .cs = 0x23, .rflags = 0x202, .rsp = initial_rsp, .ss = 0x1b};
    uint64_t tid = t->parent_view_pid;
    x86_wakeup_idle_cpu_locked(t->affinity);
    x86_unlock(sg);
    return (int64_t)tid;
}

int64_t x86_replace_process(struct process *active, struct exception_frame *frame)
{
    struct app_args args;
    if (!x86_copy_from_user(active->mm, &args, frame->rdi, sizeof(args))) { return UOS_EFAULT; }
    struct addr_space *next_mm = x86_mm_alloc_new();
    if (!next_mm) { return UOS_ENOSPC; }
    struct exception_frame next_frame = *frame;
    struct app_args next_args;
    if (!x86_load_user(next_mm, &args, &next_args, &next_frame)) {
        x86_mm_release(next_mm);
        return UOS_ENOENT;
    }
    for (unsigned i = 0; i < DATA_HANDLES; ++i) {
        if (active->files[i].used && (active->files[i].flags & UOS_CLOEXEC)) {
            (void)x86_close_file_handle(active, &active->files[i], true);
        }
    }
    struct addr_space *old_mm = active->mm;
    uint64_t flags = x86_irq_save();
    memcpy(active->fpu, x86_fpu_default, sizeof(x86_fpu_default));
    active->mm = next_mm;
    active->args = next_args;
    active->fs_base = 0;
    *frame = next_frame;
    __asm__ volatile("fxrstor64 %0" ::"m"(active->fpu) : "memory");
    x86_load_mm_cr3(next_mm);
    x86_wrmsr(0xc0000100, 0);
    x86_irq_restore(flags);
    x86_mm_release(old_mm);
    return 0;
}

int64_t x86_policy_call(struct process *p, const struct exception_frame *frame)
{
    uint64_t a = frame->rdi, b = frame->rsi, c = frame->rdx;
    if (frame->rax == UOS_SYS_POLICY_GET) {
        if (!a) { return syscall_policy_allowed(&p->policy); }
        struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
        struct process *child = x86_find_child_locked(p, a);
        int64_t result = child && child->parent_pid == p->pid && !child->is_thread
            ? (int64_t)syscall_policy_allowed(&child->policy)
            : UOS_ECHILD;
        x86_unlock(sg);
        return result;
    }
    /* Process-wide configuration stays with the leader, as on AArch64. */
    if (p->is_thread) { return UOS_EACCES; }
    struct syscall_policy next = p->policy;
    unsigned lost = 0;
    int64_t result;
    if (a == UOS_POLICY_FILTER) {
        if (!syscall_filter_size_valid(c)) { return UOS_ERROR; }
        struct uos_syscall_filter update;
        memset(&update, 0, sizeof(update));
        if (!x86_copy_from_user(p->mm, &update, b, (size_t)c)) { return UOS_EFAULT; }
        result = syscall_filter_merge(&next.filter, &update);
    } else {
        result = syscall_policy_restrict(&next, a, &lost);
    }
    if (result) { return result; }
    /* Threads keep their own handle tables and may be running on another
     * CPU, so refuse rather than revoke handles under them. */
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        const struct process *t = &x86_processes[i];
        if (t->state != PROC_FREE && t->state != PROC_ZOMBIE && t->is_thread && t->parent_pid == p->pid) {
            x86_unlock(sg);
            return UOS_EBUSY;
        }
    }
    x86_unlock(sg);
    /* Revoke handles that would keep a dropped permission, then publish. */
    if (lost & UOS_ALLOW_NETWORK) {
        close_process_net(p);
        memset(p->tcp_fds, 0, sizeof(p->tcp_fds));
    }
    if (lost & UOS_ALLOW_FILE_WRITE) {
        for (unsigned i = 0; i < DATA_HANDLES; ++i) {
            if (p->files[i].used && p->files[i].writable) { (void)x86_close_file_handle(p, &p->files[i], true); }
        }
    }
    p->policy = next;
    return 0;
}

int64_t x86_block_wait_locked(
    struct process *active, struct exception_frame *frame, uint64_t target_pid, bool thread, bool *switched)
{
    struct cpu_local *cpu = x86_this_cpu();
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    struct process *child = NULL;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *c = &x86_processes[i];
        if (c->state != PROC_FREE && c->parent_view_pid == target_pid && c->parent_pid == active->pid &&
            c->is_thread == thread) {
            child = c;
            break;
        }
    }
    if (!child) {
        x86_unlock(sg);
        return UOS_ECHILD;
    }
    if (child->state == PROC_ZOMBIE && !child->namespace_closing) {
        int64_t status = (int64_t)child->exit_status;
        memset(child, 0, sizeof(*child));
        x86_unlock(sg);
        return status;
    }
    active->wait_pid = child->pid;
    active->wait_kind = thread ? WAIT_THREAD : WAIT_CHILD;
    active->state = PROC_BLOCKED;
    active->frame = *frame;
    __asm__ volatile("fxsave64 %0" : "=m"(active->fpu)::"memory");
    cpu->active = NULL;
    x86_load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100, 0);
    x86_unlock(sg);
    if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    *switched = true;
    return 0;
}

int64_t x86_waitpid(struct process *parent, struct exception_frame *frame, bool *switched)
{
    uint64_t pid = frame->rdi, status_address = frame->rsi, options = frame->rdx;
    bool any_child = pid == UINT64_MAX;
    if ((!any_child && (int64_t)pid <= 0) || options > UOS_WNOHANG) { return UOS_ERROR; }
    if (status_address && !x86_check_user_range(parent->mm, status_address, sizeof(int32_t), true)) {
        return UOS_EFAULT;
    }

    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    uint64_t matching_pid = 0;
    for (unsigned i = 0; i < PROCESS_SLOTS; ++i) {
        struct process *child = &x86_processes[i];
        if (child->state == PROC_FREE || child->parent_pid != parent->pid || child->is_thread || child->pipe_stage ||
            (!any_child && child->parent_view_pid != pid)) {
            continue;
        }
        matching_pid = child->pid;
        if (child->state != PROC_ZOMBIE || child->namespace_closing) { continue; }
        int32_t status = child->stop_signal ? (int32_t)child->stop_signal : (int32_t)((child->exit_status & 255u) << 8);
        uint64_t visible_pid = child->parent_view_pid;
        /* Only this running parent can reap its zombie. Copyout may send a TLB shootdown. */
        x86_unlock(guard);
        if (status_address && !x86_copy_to_user(parent->mm, status_address, &status, sizeof(status))) {
            return UOS_EFAULT;
        }
        guard = x86_lock(&x86_sched_lock);
        memset(child, 0, sizeof(*child));
        x86_unlock(guard);
        return (int64_t)visible_pid;
    }
    if (!matching_pid || options == UOS_WNOHANG) {
        x86_unlock(guard);
        return matching_pid ? 0 : UOS_ECHILD;
    }
    parent->wait_pid = any_child ? 0 : matching_pid;
    frame->rip -= 2;
    x86_park_current_locked(parent, frame, WAIT_POSIX_CHILD, guard, switched);
    return 0;
}

void x86_yield_to_scheduler(struct process *active, struct exception_frame *frame, bool *switched)
{
    struct cpu_local *cpu = x86_this_cpu();
    struct x86_lock_guard sg = x86_lock(&x86_sched_lock);
    active->frame = *frame;
    active->state = PROC_RUNNABLE;
    __asm__ volatile("fxsave64 %0" : "=m"(active->fpu)::"memory");
    cpu->active = NULL;
    x86_load_mm_cr3(NULL);
    x86_wrmsr(0xc0000100, 0);
    x86_unlock(sg);
    if (!x86_switch_to_next_in_trap(frame)) { x86_enter_idle(cpu->sched_rsp); }
    *switched = true;
}

struct byte_pipe *x86_stage_pipe(const struct process *p, bool reading)
{
    if (!p->pipe_stage) { return NULL; }
    unsigned stage = p->pipe_stage - 1;
    if (reading) { return stage ? &x86_pipeline.rings[stage - 1] : NULL; }
    return stage + 1 < x86_pipeline.count ? &x86_pipeline.rings[stage] : NULL;
}

void x86_wake_pipe_waiters_locked(uint64_t now)
{
    for (unsigned i = 0; i < x86_pipeline.count; ++i) {
        struct process *p = x86_pipeline.stages[i];
        if (!p || p->state != PROC_BLOCKED) { continue; }
        bool reading = p->wait_kind == WAIT_PIPE_READ;
        if (!reading && p->wait_kind != WAIT_PIPE_WRITE) { continue; }
        struct byte_pipe *ring = x86_stage_pipe(p, reading);
        bool ready = reading ? ring->count || !ring->writer
                             : !ring->reader || p->pipe_wait_bytes <= BYTE_PIPE_CAPACITY - ring->count;
        if (ready || now >= p->deadline_tick || p->cancel_pending) {
            p->wait_kind = WAIT_NONE;
            p->state = PROC_RUNNABLE;
            x86_wakeup_idle_cpu_locked(p->affinity);
        }
    }
}

void x86_close_stage_endpoint_locked(struct process *p, bool reading)
{
    struct byte_pipe *ring = x86_stage_pipe(p, reading);
    if (!ring) { return; }
    if (reading) {
        byte_pipe_close_reader(ring);
    } else {
        byte_pipe_close_writer(ring);
    }
}

static void finish_pipeline_stage(struct process *p, unsigned status)
{
    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    unsigned index = p->pipe_stage - 1;
    x86_pipeline.status[index] = status ? (int)status : p->stream_error;
    x86_close_stage_endpoint_locked(p, true);
    x86_close_stage_endpoint_locked(p, false);
    memset(p, 0, sizeof(*p));
    x86_pipeline.stages[index] = NULL;
    if (--x86_pipeline.remaining) {
        x86_wake_pipe_waiters_locked(x86_now_ticks());
        reap_namespaces_locked();
        x86_unlock(guard);
        return;
    }
    int64_t result = 0;
    for (unsigned i = 0; i < x86_pipeline.count; ++i) {
        if (x86_pipeline.status[i]) { result = x86_pipeline.status[i]; }
    }
    /* File publication may block. The parent stays parked and the pipeline stays reserved. */
    x86_unlock(guard);
    if (x86_pipeline.output.used) {
        if (!result) { result = x86_commit_process_file(&x86_pipeline.output, &x86_pipeline.initial_output_size); }
        if (x86_pipeline.output.buf) { (void)x86_kheap_free(x86_pipeline.output.buf); }
    }
    guard = x86_lock(&x86_sched_lock);
    struct process *parent = x86_pipeline.parent;
    memset(&x86_pipeline, 0, sizeof(x86_pipeline));
    parent->frame.rax = (uint64_t)result;
    parent->wait_kind = WAIT_NONE;
    parent->state = PROC_RUNNABLE;
    x86_wakeup_idle_cpu_locked(parent->affinity);
    reap_namespaces_locked();
    x86_unlock(guard);
}

static size_t stream_path_length(const char *path, size_t capacity)
{
    size_t len = 0;
    while (len < capacity && path[len]) { ++len; }
    return len;
}

int64_t x86_start_pipeline(struct process *p, struct exception_frame *frame, bool *switched)
{
    bool chain = frame->rax == UOS_SYS_PIPE_CHAIN;
    uint64_t count = chain ? frame->rsi : 2;
    uint64_t seconds = frame->rdx;
    uint64_t flags = chain ? frame->r8 : frame->rax == UOS_SYS_PIPE_APPEND ? UOS_PIPE_APPEND : 0;
    bool append = (flags & UOS_PIPE_APPEND) != 0;
    if (count < 2 || count > UOS_PIPE_STAGES || !seconds || seconds > 30 ||
        (flags & ~(uint64_t)(UOS_PIPE_APPEND | UOS_PIPE_INHERIT_STREAMS))) {
        return UOS_ERROR;
    }
    if (p->pipe_stage || p->is_thread) { return UOS_EBUSY; }

    struct uos_stdio io = {0};
    if (frame->r10 && !x86_copy_from_user(p->mm, &io, frame->r10, sizeof(io))) { return UOS_EFAULT; }
    size_t input_bytes = stream_path_length(io.input, sizeof(io.input));
    size_t output_bytes = stream_path_length(io.output, sizeof(io.output));
    if (input_bytes == sizeof(io.input) || output_bytes == sizeof(io.output) || (append && !output_bytes)) {
        return UOS_ERROR;
    }
    /* The kernel opens the output file for the last stage; that is a write by the caller. */
    if (output_bytes && (p->policy.denied & UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    struct app_args args[UOS_PIPE_STAGES];
    if (chain) {
        if (!x86_copy_from_user(p->mm, args, frame->rdi, (size_t)count * sizeof(args[0]))) { return UOS_EFAULT; }
    } else if (!x86_copy_from_user(p->mm, &args[0], frame->rdi, sizeof(args[0])) ||
               !x86_copy_from_user(p->mm, &args[1], frame->rsi, sizeof(args[1]))) {
        return UOS_EFAULT;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!app_args_valid(&args[i])) { return UOS_ERROR; }
    }

    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    if (x86_pipeline.count || !namespace_open(p)) {
        x86_unlock(guard);
        return UOS_EBUSY;
    }
    for (unsigned i = 0; i < count; ++i) {
        struct process *stage = alloc_process_slot_locked();
        if (!stage) {
            while (i) {
                x86_pipeline.stages[--i]->state = PROC_FREE;
                x86_pipeline.stages[i] = NULL;
            }
            x86_unlock(guard);
            return UOS_ENOSPC;
        }
        stage->state = PROC_RESERVED;
        x86_pipeline.stages[i] = stage;
    }
    x86_pipeline.parent = p;
    x86_pipeline.remaining = x86_pipeline.count = (unsigned)count;
    x86_unlock(guard);

    int64_t error = UOS_ENOSPC;
    for (unsigned i = 0; i < count; ++i) {
        struct process *stage = x86_pipeline.stages[i];
        stage->mm = x86_mm_alloc_new();
        if (!stage->mm) { goto failed; }
        if (!x86_load_user(stage->mm, &args[i], &stage->args, &stage->frame)) {
            error = UOS_ENOENT;
            goto failed;
        }
        memcpy(stage->fpu, x86_fpu_default, sizeof(x86_fpu_default));
    }
    struct process *first = x86_pipeline.stages[0], *last = x86_pipeline.stages[count - 1];
    if (input_bytes) {
        struct exception_frame open = {.rax = UOS_SYS_OPEN, .rsi = input_bytes, .rdx = UOS_READ};
        error = x86_data_io_path(first, &open, io.input);
        if (error < 0) { goto failed; }
        first->stream_input = (unsigned)error;
    }
    if (output_bytes) {
        struct exception_frame open = {
            .rax = UOS_SYS_OPEN, .rsi = output_bytes, .rdx = UOS_WRITE | UOS_CREATE | (append ? UOS_APPEND : UOS_EXCL)};
        error = x86_data_io_path(last, &open, io.output);
        if (error < 0) { goto failed; }
        last->stream_output = (unsigned)error;
        x86_pipeline.initial_output_size = last->files[last->stream_output - 1].size;
    }

    guard = x86_lock(&x86_sched_lock);
    if (!namespace_open(p)) {
        x86_unlock(guard);
        error = UOS_EINTR;
        goto failed;
    }
    uint64_t deadline = x86_now_ticks() + seconds * 100;
    if (p->deadline_tick && p->deadline_tick < deadline) { deadline = p->deadline_tick; }
    for (unsigned i = 0; i < count; ++i) {
        struct process *stage = x86_pipeline.stages[i];
        stage->pid = __atomic_fetch_add(&x86_next_pid, 1, __ATOMIC_RELAXED);
        stage->parent_pid = p->pid;
        stage->policy = p->policy;
        namespace_inherit(p, stage, false);
        stage->pipe_stage = i + 1;
        stage->deadline_tick = deadline;
        stage->affinity = p->affinity;
        stage->cpuset = p->cpuset;
        stage->quantum_ticks = x86_quantum(p);
        stage->state = PROC_RUNNABLE;
        if (i + 1 < count) { byte_pipe_init(&x86_pipeline.rings[i]); }
    }
    x86_wakeup_idle_cpu_locked(p->affinity);
    x86_park_current_locked(p, frame, WAIT_PIPELINE, guard, switched);
    return 0;

failed:
    for (unsigned i = 0; i < count; ++i) {
        struct process *stage = x86_pipeline.stages[i];
        x86_mm_release(stage->mm);
        close_process_files(stage);
    }
    guard = x86_lock(&x86_sched_lock);
    for (unsigned i = 0; i < count; ++i) { memset(x86_pipeline.stages[i], 0, sizeof(*p)); }
    memset(&x86_pipeline, 0, sizeof(x86_pipeline));
    x86_unlock(guard);
    return error;
}

static int64_t pipe_transfer(
    struct process *p, struct exception_frame *frame, struct byte_pipe *ring, uint64_t address, size_t bytes,
    bool reading, bool *switched)
{
    unsigned char buffer[BYTE_PIPE_CAPACITY];
    if (bytes > sizeof(buffer)) { bytes = sizeof(buffer); }
    if (!reading && !x86_copy_from_user(p->mm, buffer, address, bytes)) { return UOS_EFAULT; }
    struct x86_lock_guard guard = x86_lock(&x86_sched_lock);
    size_t count = bytes;
    enum byte_pipe_result result =
        reading ? byte_pipe_peek(ring, buffer, bytes, &count) : byte_pipe_write(ring, buffer, bytes);
    if (result == BYTE_PIPE_AGAIN) {
        /* Resume at the two-byte SYSCALL instruction to retry after the peer makes progress. */
        frame->rip -= 2;
        p->pipe_wait_bytes = bytes;
        x86_park_current_locked(p, frame, reading ? WAIT_PIPE_READ : WAIT_PIPE_WRITE, guard, switched);
        return 0;
    }
    if (result != BYTE_PIPE_OK || !count) {
        x86_unlock(guard);
        return result == BYTE_PIPE_OK ? 0 : UOS_EPIPE;
    }
    if (reading) {
        /* There is one reader. Writers can append, but cannot change the bytes being copied. */
        x86_unlock(guard);
        if (!x86_copy_to_user(p->mm, address, buffer, count)) { return UOS_EFAULT; }
        guard = x86_lock(&x86_sched_lock);
        if (byte_pipe_read(ring, buffer, count, &count) != BYTE_PIPE_OK) { x86_fault(); }
    }
    x86_wake_pipe_waiters_locked(x86_now_ticks());
    x86_unlock(guard);
    return (int64_t)count;
}

int64_t x86_standard_io(
    struct process *p, struct exception_frame *frame, unsigned fd, uint64_t address, uint64_t bytes, bool *switched)
{
    if (p->closed_streams & (1u << fd)) { return UOS_EBADF; }
    if (bytes > PAGE) { return UOS_EFAULT; }
    if (!bytes) { return 0; }
    if (fd < 2) {
        bool reading = fd == 0;
        struct byte_pipe *ring = x86_stage_pipe(p, reading);
        if (ring) { return pipe_transfer(p, frame, ring, address, (size_t)bytes, reading, switched); }
        unsigned handle = reading ? p->stream_input : p->stream_output;
        if (handle) {
            struct exception_frame file = {
                .rax = reading ? UOS_SYS_READ : UOS_SYS_WRITE_FILE, .rdi = handle, .rsi = address, .rdx = bytes};
            int64_t result = x86_data_io(p, &file);
            if (!reading && result < 0) { p->stream_error = (int)result; }
            return result;
        }
        if (reading) { return 0; }
    }
    char *buf = x86_kheap_alloc((size_t)bytes + 1);
    if (!buf) { return UOS_ENOMEM; }
    if (!x86_copy_from_user(p->mm, buf, address, (size_t)bytes)) {
        (void)x86_kheap_free(buf);
        return UOS_EFAULT;
    }
    buf[bytes] = 0;
    x86_console_print(buf);
    (void)x86_kheap_free(buf);
    return (int64_t)bytes;
}
