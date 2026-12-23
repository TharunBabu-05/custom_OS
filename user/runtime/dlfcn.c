#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "libc.h"
#include "user.h"

enum {
    DLFCN_SLOTS = 8,
    DLFCN_PATH_MAX = 128,
    DLFCN_FILE_MAX = 262144,
    DLFCN_PAGE = 4096,
    DLFCN_JIT_MAX = 16 * 4096,
    DLFCN_PH_MAX = 16,
    DLFCN_PT_LOAD = 1,
    DLFCN_PT_DYNAMIC = 2,
    DLFCN_PT_INTERP = 3,
    DLFCN_PF_X = 1,
    DLFCN_PF_W = 2,
    DLFCN_PF_R = 4,
    DLFCN_ET_DYN = 3,
    DLFCN_DT_NULL = 0,
    DLFCN_DT_NEEDED = 1,
    DLFCN_DT_HASH = 4,
    DLFCN_DT_STRTAB = 5,
    DLFCN_DT_SYMTAB = 6,
    DLFCN_DT_RELA = 7,
    DLFCN_DT_RELASZ = 8,
    DLFCN_DT_RELAENT = 9,
    DLFCN_DT_STRSZ = 10,
    DLFCN_DT_SYMENT = 11,
    DLFCN_DT_REL = 17,
    DLFCN_DT_JMPREL = 23
};

#if defined(__aarch64__)
enum { DLFCN_MACHINE = 183, DLFCN_R_RELATIVE = 1027 };
#elif defined(__riscv) && __riscv_xlen == 64
enum { DLFCN_MACHINE = 243, DLFCN_R_RELATIVE = 3 };
#elif defined(__x86_64__)
enum { DLFCN_MACHINE = 62, DLFCN_R_RELATIVE = 8 };
#else
enum { DLFCN_MACHINE = 0, DLFCN_R_RELATIVE = 0 };
#endif

struct dl_handle {
    bool used;
    unsigned refs;
    char path[DLFCN_PATH_MAX];
    uintptr_t bias;
    uintptr_t exec_base;
    size_t exec_size;
    uintptr_t data_base;
    size_t data_size;
    uint64_t exec_first, exec_end;
    uint64_t data_first, data_end;
    uint64_t symtab_va, strtab_va, strsz, syment, nchain;
};

static struct dl_handle dl_slots[DLFCN_SLOTS];
static char dl_last_error[96];
static bool dl_has_error;

static void *dl_fail(const char *message)
{
    size_t n = 0;
    while (message[n] && n + 1 < sizeof(dl_last_error)) {
        dl_last_error[n] = message[n];
        ++n;
    }
    dl_last_error[n] = 0;
    dl_has_error = true;
    return NULL;
}

static uint16_t rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, sizeof(v)); }

static uint64_t page_down(uint64_t v) { return v & ~(uint64_t)(DLFCN_PAGE - 1); }
static bool page_up(uint64_t v, uint64_t *out)
{
    if (v > UINT64_MAX - (DLFCN_PAGE - 1)) { return false; }
    *out = (v + DLFCN_PAGE - 1) & ~(uint64_t)(DLFCN_PAGE - 1);
    return true;
}

static bool range_inside(uint64_t start, uint64_t len, uint64_t first, uint64_t end)
{ return first < end && start >= first && start <= end && len <= end - start; }

static uint8_t *va_to_ptr(const struct dl_handle *h, uint64_t va, uint64_t len)
{
    if (range_inside(va, len, h->exec_first, h->exec_end)) {
        return (uint8_t *)(h->exec_base + (uintptr_t)(va - h->exec_first));
    }
    if (h->data_size && range_inside(va, len, h->data_first, h->data_end)) {
        return (uint8_t *)(h->data_base + (uintptr_t)(va - h->data_first));
    }
    return NULL;
}

static bool sym_name_eq(const char *strtab, uint64_t strsz, uint32_t offset, const char *name)
{
    if (offset >= strsz) { return false; }
    size_t i = 0;
    while (offset + i < strsz) {
        char c = strtab[offset + i];
        if (c != name[i]) { return false; }
        if (!c) { return true; }
        ++i;
    }
    return false;
}

char *dlerror(void)
{
    if (!dl_has_error) { return NULL; }
    dl_has_error = false;
    return dl_last_error;
}

static void dl_release_maps(struct dl_handle *h)
{
    if (h->data_base && h->data_size) { (void)uos_munmap((void *)h->data_base, h->data_size); }
    if (h->exec_base && h->exec_size) { (void)uos_munmap((void *)h->exec_base, h->exec_size); }
    memset(h, 0, sizeof(*h));
}

void *dlopen(const char *path, int flags)
{
    if (!DLFCN_MACHINE) { return dl_fail("dlopen: unsupported architecture"); }
    if (!path || !path[0]) { return dl_fail("dlopen: main image lookup unsupported"); }
    if (flags & ~(RTLD_LAZY | RTLD_NOW | RTLD_LOCAL)) { return dl_fail("dlopen: unsupported flags"); }
    if (!(flags & (RTLD_LAZY | RTLD_NOW))) { return dl_fail("dlopen: missing binding mode"); }
    size_t path_len = strlen(path);
    if (path_len >= DLFCN_PATH_MAX) { return dl_fail("dlopen: path too long"); }

    struct dl_handle *slot = NULL;
    for (unsigned i = 0; i < DLFCN_SLOTS; ++i) {
        if (dl_slots[i].used && !strcmp(dl_slots[i].path, path)) {
            if (dl_slots[i].refs == UINT32_MAX) { return dl_fail("dlopen: refcount overflow"); }
            ++dl_slots[i].refs;
            return &dl_slots[i];
        }
        if (!dl_slots[i].used && !slot) { slot = &dl_slots[i]; }
    }
    if (!slot) { return dl_fail("dlopen: handle table full"); }

    int64_t fd = uos_nfd_open(path, UOS_READ);
    if (fd < 0) { return dl_fail("dlopen: cannot open object"); }
    struct uos_file_info info = {0};
    if (uos_nfd_fstat((unsigned)fd, &info) != 0 || !info.bytes || info.bytes < 64 || info.bytes > DLFCN_FILE_MAX) {
        (void)uos_nfd_close((unsigned)fd);
        return dl_fail("dlopen: invalid object size");
    }
    size_t file_size = (size_t)info.bytes;
    uint8_t *image = malloc(file_size);
    if (!image) {
        (void)uos_nfd_close((unsigned)fd);
        return dl_fail("dlopen: out of memory");
    }
    size_t got = 0;
    while (got < file_size) {
        int64_t n = uos_nfd_read((unsigned)fd, image + got, file_size - got);
        if (n <= 0) {
            free(image);
            (void)uos_nfd_close((unsigned)fd);
            return dl_fail("dlopen: read failed");
        }
        got += (size_t)n;
    }
    (void)uos_nfd_close((unsigned)fd);

    if (memcmp(
            image,
            "\x7f"
            "ELF",
            4) != 0 ||
        image[4] != 2 || image[5] != 1 || image[6] != 1 || rd16(image + 16) != DLFCN_ET_DYN ||
        rd16(image + 18) != DLFCN_MACHINE || rd16(image + 52) != 64 || rd16(image + 54) != 56) {
        free(image);
        return dl_fail("dlopen: unsupported ELF header");
    }
    uint64_t phoff = rd64(image + 32);
    uint16_t phnum = rd16(image + 56);
    if (!phnum || phnum > DLFCN_PH_MAX || phoff < 64 || phoff > file_size || (uint64_t)phnum * 56 > file_size - phoff) {
        free(image);
        return dl_fail("dlopen: invalid program headers");
    }

    struct seg {
        uint64_t off, va, filesz, memsz;
        uint32_t flags;
    };
    struct seg loads[DLFCN_PH_MAX];
    unsigned load_count = 0;
    bool has_dyn = false;
    uint64_t dyn_off = 0, dyn_size = 0;
    for (unsigned i = 0; i < phnum; ++i) {
        const uint8_t *ph = image + phoff + (size_t)i * 56;
        uint32_t type = rd32(ph), pflags = rd32(ph + 4);
        uint64_t off = rd64(ph + 8), va = rd64(ph + 16), filesz = rd64(ph + 32), memsz = rd64(ph + 40);
        if (type == DLFCN_PT_INTERP) {
            free(image);
            return dl_fail("dlopen: PT_INTERP unsupported");
        }
        if (type == DLFCN_PT_DYNAMIC) {
            if (has_dyn || off > file_size || filesz > file_size - off || filesz % 16) {
                free(image);
                return dl_fail("dlopen: invalid PT_DYNAMIC");
            }
            has_dyn = true;
            dyn_off = off;
            dyn_size = filesz;
            continue;
        }
        if (type != DLFCN_PT_LOAD) { continue; }
        if ((pflags & (DLFCN_PF_W | DLFCN_PF_X)) == (DLFCN_PF_W | DLFCN_PF_X) || !(pflags & DLFCN_PF_R) ||
            filesz > memsz || off > file_size || filesz > file_size - off ||
            (va & (DLFCN_PAGE - 1)) != (off & (DLFCN_PAGE - 1))) {
            free(image);
            return dl_fail("dlopen: unsafe PT_LOAD segment");
        }
        if (!memsz) { continue; }
        loads[load_count++] = (struct seg){off, va, filesz, memsz, pflags};
    }
    if (!load_count || !has_dyn) {
        free(image);
        return dl_fail("dlopen: missing load or dynamic segment");
    }

    bool have_exec = false, have_data = false;
    uint64_t exec_first = 0, exec_end = 0, data_first = 0, data_end = 0;
    uint64_t ro_first = 0, ro_end = 0;
    uint64_t prev_end = 0;
    for (unsigned i = 0; i < load_count; ++i) {
        uint64_t seg_first = page_down(loads[i].va), seg_end = 0;
        if (loads[i].va > UINT64_MAX - loads[i].memsz || !page_up(loads[i].va + loads[i].memsz, &seg_end)) {
            free(image);
            return dl_fail("dlopen: segment address overflow");
        }
        if (i && seg_first < prev_end) {
            free(image);
            return dl_fail("dlopen: overlapping or unsorted segments");
        }
        prev_end = seg_end;
        if (loads[i].flags & DLFCN_PF_X) {
            if (have_data) {
                free(image);
                return dl_fail("dlopen: executable segment must precede data");
            }
            if (!have_exec) {
                exec_first = seg_first;
                exec_end = seg_end;
                have_exec = true;
            } else if (seg_first == exec_end) {
                exec_end = seg_end;
            } else {
                free(image);
                return dl_fail("dlopen: discontiguous executable segments");
            }
        } else {
            if (!have_exec) {
                free(image);
                return dl_fail("dlopen: executable segment must come first");
            }
            if (!have_data) {
                data_first = seg_first;
                data_end = seg_end;
                have_data = true;
            } else {
                data_end = seg_end;
            }
            if (!(loads[i].flags & DLFCN_PF_W)) {
                if (!ro_end) {
                    ro_first = seg_first;
                    ro_end = seg_end;
                } else if (seg_first == ro_end) {
                    ro_end = seg_end;
                } else {
                    free(image);
                    return dl_fail("dlopen: discontiguous read-only segments");
                }
            }
        }
    }
    if (!have_exec || exec_end <= exec_first || exec_end - exec_first > DLFCN_JIT_MAX) {
        free(image);
        return dl_fail("dlopen: executable range exceeds W^X limit");
    }
    if (have_data && (data_end <= data_first || data_end - data_first > DLFCN_FILE_MAX)) {
        free(image);
        return dl_fail("dlopen: data range invalid");
    }

    uint64_t symtab_va = 0, strtab_va = 0, strsz = 0, syment = 0, hash_va = 0;
    uint64_t rela_va = 0, relasz = 0, relaent = 0;
    bool have_symtab = false, have_strtab = false, have_hash = false;
    for (uint64_t at = 0; at < dyn_size; at += 16) {
        const uint8_t *d = image + dyn_off + at;
        int64_t tag = (int64_t)rd64(d);
        uint64_t val = rd64(d + 8);
        if (tag == DLFCN_DT_NULL) { break; }
        if (tag == DLFCN_DT_NEEDED || tag == DLFCN_DT_REL || tag == DLFCN_DT_JMPREL) {
            free(image);
            return dl_fail("dlopen: unsupported dynamic dependency or relocation");
        }
        switch (tag) {
            case DLFCN_DT_SYMTAB:
                symtab_va = val;
                have_symtab = true;
                break;
            case DLFCN_DT_STRTAB:
                strtab_va = val;
                have_strtab = true;
                break;
            case DLFCN_DT_STRSZ: strsz = val; break;
            case DLFCN_DT_SYMENT: syment = val; break;
            case DLFCN_DT_HASH:
                hash_va = val;
                have_hash = true;
                break;
            case DLFCN_DT_RELA: rela_va = val; break;
            case DLFCN_DT_RELASZ: relasz = val; break;
            case DLFCN_DT_RELAENT: relaent = val; break;
            default: break;
        }
    }
    if (!have_symtab || !have_strtab || !have_hash || !strsz || syment != 24 ||
        (relasz && (!rela_va || relaent != 24 || relasz % 24))) {
        free(image);
        return dl_fail("dlopen: missing required dynamic metadata");
    }

    struct dl_handle h = {0};
    h.exec_first = exec_first;
    h.exec_end = exec_end;
    h.exec_size = (size_t)(exec_end - exec_first);
    int64_t mapped =
        uos_mmap(NULL, h.exec_size, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT, 0, 0);
    if (mapped <= 0) {
        free(image);
        return dl_fail("dlopen: cannot allocate W^X code region");
    }
    h.exec_base = (uintptr_t)mapped;
    h.bias = h.exec_base - (uintptr_t)exec_first;
    if (have_data) {
        h.data_first = data_first;
        h.data_end = data_end;
        h.data_size = (size_t)(data_end - data_first);
        uintptr_t want = h.exec_base + (uintptr_t)(data_first - exec_first);
        int64_t dmapped =
            uos_mmap((void *)want, h.data_size, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
        if (dmapped <= 0 || (uintptr_t)dmapped != want) {
            if (dmapped > 0) { (void)uos_munmap((void *)(uintptr_t)dmapped, h.data_size); }
            dl_release_maps(&h);
            free(image);
            return dl_fail("dlopen: cannot allocate contiguous data region");
        }
        h.data_base = (uintptr_t)dmapped;
    }

    for (unsigned i = 0; i < load_count; ++i) {
        if (!loads[i].filesz) { continue; }
        uint8_t *dst = va_to_ptr(&h, loads[i].va, loads[i].filesz);
        if (!dst) {
            dl_release_maps(&h);
            free(image);
            return dl_fail("dlopen: segment destination out of bounds");
        }
        memcpy(dst, image + loads[i].off, (size_t)loads[i].filesz);
    }
    free(image);
    image = NULL;

    const uint8_t *hash_ptr = va_to_ptr(&h, hash_va, 8);
    if (!hash_ptr) {
        dl_release_maps(&h);
        return dl_fail("dlopen: invalid DT_HASH");
    }
    uint32_t nchain = rd32(hash_ptr + 4);
    if (!nchain || nchain > 1024 || !va_to_ptr(&h, symtab_va, (uint64_t)nchain * 24) ||
        !va_to_ptr(&h, strtab_va, strsz)) {
        dl_release_maps(&h);
        return dl_fail("dlopen: invalid symbol or string table");
    }
    h.symtab_va = symtab_va;
    h.strtab_va = strtab_va;
    h.strsz = strsz;
    h.syment = syment;
    h.nchain = nchain;

    if (relasz) {
        const uint8_t *rela = va_to_ptr(&h, rela_va, relasz);
        if (!rela) {
            dl_release_maps(&h);
            return dl_fail("dlopen: invalid DT_RELA");
        }
        for (uint64_t at = 0; at < relasz; at += 24) {
            uint64_t r_offset = rd64(rela + at);
            uint64_t r_info = rd64(rela + at + 8);
            int64_t r_addend = (int64_t)rd64(rela + at + 16);
            if ((uint32_t)r_info != DLFCN_R_RELATIVE || (r_info >> 32) != 0) {
                dl_release_maps(&h);
                return dl_fail("dlopen: unsupported relocation type");
            }
            uint8_t *target = va_to_ptr(&h, r_offset, 8);
            if (!target) {
                dl_release_maps(&h);
                return dl_fail("dlopen: relocation target out of bounds");
            }
            wr64(target, (uint64_t)h.bias + (uint64_t)r_addend);
        }
    }

    if (ro_end > ro_first) {
        uint8_t *ro_ptr = va_to_ptr(&h, ro_first, ro_end - ro_first);
        if (!ro_ptr || uos_mprotect(ro_ptr, (size_t)(ro_end - ro_first), UOS_READ) != 0) {
            dl_release_maps(&h);
            return dl_fail("dlopen: failed to protect read-only segment");
        }
    }
    if (uos_mprotect((void *)h.exec_base, h.exec_size, UOS_READ | UOS_PROT_EXEC) != 0) {
        dl_release_maps(&h);
        return dl_fail("dlopen: failed to seal W^X code region");
    }

    h.used = true;
    h.refs = 1;
    memcpy(h.path, path, path_len + 1);
    *slot = h;
    return slot;
}

void *dlsym(void *handle, const char *symbol)
{
    if (!handle || !symbol || !symbol[0]) { return dl_fail("dlsym: invalid argument"); }
    struct dl_handle *h = handle;
    if (h < dl_slots || h >= dl_slots + DLFCN_SLOTS || !h->used) { return dl_fail("dlsym: invalid handle"); }
    const uint8_t *symtab = va_to_ptr(h, h->symtab_va, h->nchain * h->syment);
    const char *strtab = (const char *)va_to_ptr(h, h->strtab_va, h->strsz);
    if (!symtab || !strtab) { return dl_fail("dlsym: table unavailable"); }
    for (uint64_t i = 1; i < h->nchain; ++i) {
        const uint8_t *s = symtab + i * h->syment;
        uint32_t st_name = rd32(s);
        uint8_t st_info = s[4];
        uint16_t st_shndx = rd16(s + 6);
        uint64_t st_value = rd64(s + 8);
        if (!st_shndx || (st_info >> 4) == 0) { continue; }
        if (!sym_name_eq(strtab, h->strsz, st_name, symbol)) { continue; }
        void *addr = va_to_ptr(h, st_value, 1);
        if (!addr) { return dl_fail("dlsym: symbol outside mapped image"); }
        return addr;
    }
    return dl_fail("dlsym: symbol not found");
}

int dlclose(void *handle)
{
    if (!handle) {
        (void)dl_fail("dlclose: invalid handle");
        return -1;
    }
    struct dl_handle *h = handle;
    if (h < dl_slots || h >= dl_slots + DLFCN_SLOTS || !h->used) {
        (void)dl_fail("dlclose: invalid handle");
        return -1;
    }
    if (--h->refs > 0) { return 0; }
    dl_release_maps(h);
    return 0;
}
