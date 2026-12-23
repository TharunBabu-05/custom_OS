#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stub OurOS runtime types/syscalls before including dlfcn.c directly. */
#define OUR_OS_USER_RUNTIME_H
#define OUR_OS_LIBC_H
#define UOS_READ 1u
#define UOS_WRITE 2u
#define UOS_PROT_EXEC 4u
#define UOS_MAP_PRIVATE 1u
#define UOS_MAP_ANON 4u
#define UOS_MAP_JIT 32u

struct uos_file_info {
    uint64_t bytes;
};

static uint8_t mock_file[65536];
static size_t mock_file_size;
static uint8_t mock_arena[16 * 4096 * 4];
static size_t mock_arena_used;
static unsigned last_exec_prot, last_ro_prot, unmap_count;
static bool fail_data_hint;

static int64_t uos_nfd_open(const char *path, unsigned flags)
{
    (void)flags;
    return path && !strcmp(path, "/tmp/plugin.so") ? 3 : -1;
}
static int64_t uos_nfd_fstat(unsigned fd, struct uos_file_info *info)
{
    if (fd != 3 || !info) { return -1; }
    info->bytes = mock_file_size;
    return 0;
}
static int64_t uos_nfd_read(unsigned fd, void *buf, size_t n)
{
    if (fd != 3 || n > mock_file_size) { return -1; }
    memcpy(buf, mock_file, n);
    return (int64_t)n;
}
static int64_t uos_nfd_close(unsigned fd) { return fd == 3 ? 0 : -1; }

static int64_t uos_mmap(void *hint, size_t bytes, unsigned prot, unsigned flags, uint64_t fd, uint64_t off)
{
    (void)fd;
    (void)off;
    (void)prot;
    if (!bytes || (bytes & 4095u)) { return -1; }
    if (hint) {
        if (fail_data_hint) { return -1; }
        uintptr_t base = (uintptr_t)hint;
        if (base < (uintptr_t)mock_arena || base + bytes > (uintptr_t)mock_arena + sizeof(mock_arena)) { return -1; }
        return (int64_t)base;
    }
    if (!(flags & UOS_MAP_JIT)) { return -1; }
    if (mock_arena_used + bytes > sizeof(mock_arena)) { return -1; }
    uintptr_t base = (uintptr_t)mock_arena + mock_arena_used;
    mock_arena_used += bytes + 4096 * 2;
    memset((void *)base, 0, bytes);
    return (int64_t)base;
}
static int64_t uos_mprotect(void *addr, size_t bytes, unsigned prot)
{
    (void)addr;
    (void)bytes;
    if (prot == (UOS_READ | UOS_PROT_EXEC)) {
        last_exec_prot = prot;
        return 0;
    }
    if (prot == UOS_READ) {
        last_ro_prot = prot;
        return 0;
    }
    return -1;
}
static int64_t uos_munmap(void *addr, size_t bytes)
{
    (void)addr;
    (void)bytes;
    ++unmap_count;
    return 0;
}

#include "../user/runtime/dlfcn.c"

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void
build_plugin(uint32_t exec_flags, bool with_interp, bool with_needed, uint32_t rel_type, uint64_t exec_memsz)
{
    memset(mock_file, 0, sizeof(mock_file));
    mock_file_size = 12288;
    memcpy(
        mock_file,
        "\x7f"
        "ELF",
        4);
    mock_file[4] = 2;
    mock_file[5] = 1;
    mock_file[6] = 1;
    put16(mock_file + 16, 3);
    put16(mock_file + 18, DLFCN_MACHINE);
    put32(mock_file + 20, 1);
    put64(mock_file + 32, 64);
    put16(mock_file + 52, 64);
    put16(mock_file + 54, 56);
    uint16_t phnum = with_interp ? 5 : 4;
    put16(mock_file + 56, phnum);

    /* PH 0: RX segment at 0x0000..0x1000 */
    uint8_t *ph = mock_file + 64;
    put32(ph + 0, DLFCN_PT_LOAD);
    put32(ph + 4, exec_flags);
    put64(ph + 8, 0);
    put64(ph + 16, 0);
    put64(ph + 32, 4096);
    put64(ph + 40, exec_memsz);
    /* PH 1: RO segment at 0x1000..0x2000 containing hash/symtab/strtab/dynamic */
    ph += 56;
    put32(ph + 0, DLFCN_PT_LOAD);
    put32(ph + 4, DLFCN_PF_R);
    put64(ph + 8, 4096);
    put64(ph + 16, 4096);
    put64(ph + 32, 4096);
    put64(ph + 40, 4096);
    /* PH 2: RW segment at 0x2000..0x3000 with one relocated pointer */
    ph += 56;
    put32(ph + 0, DLFCN_PT_LOAD);
    put32(ph + 4, DLFCN_PF_R | DLFCN_PF_W);
    put64(ph + 8, 8192);
    put64(ph + 16, 8192);
    put64(ph + 32, 4096);
    put64(ph + 40, 4096);
    /* PH 3: PT_DYNAMIC at offset 0x1200 */
    ph += 56;
    put32(ph + 0, DLFCN_PT_DYNAMIC);
    put32(ph + 4, DLFCN_PF_R);
    put64(ph + 8, 0x1200);
    put64(ph + 16, 0x1200);
    put64(ph + 32, 16 * 10);
    put64(ph + 40, 16 * 10);
    if (with_interp) {
        ph += 56;
        put32(ph + 0, DLFCN_PT_INTERP);
        put32(ph + 4, DLFCN_PF_R);
        put64(ph + 8, 0x1300);
        put64(ph + 16, 0x1300);
        put64(ph + 32, 8);
        put64(ph + 40, 8);
    }

    /* DT_HASH at 0x1000: nbucket=1, nchain=2 */
    put32(mock_file + 0x1000, 1);
    put32(mock_file + 0x1004, 2);
    /* DT_SYMTAB at 0x1020: entry 0 null, entry 1 global "plugin_fn" -> 0x0200 */
    uint8_t *sym = mock_file + 0x1020 + 24;
    put32(sym + 0, 1);
    sym[4] = (1 << 4) | 2;
    put16(sym + 6, 1);
    put64(sym + 8, 0x200);
    put64(sym + 16, 4);
    /* DT_STRTAB at 0x1080: "\0plugin_fn\0" */
    memcpy(mock_file + 0x1080, "\0plugin_fn\0", 11);
    /* DT_RELA at 0x1100: relocate 0x2000 = bias + 0x200 */
    put64(mock_file + 0x1100, 0x2000);
    put64(mock_file + 0x1108, rel_type);
    put64(mock_file + 0x1110, 0x200);
    /* Dynamic entries at 0x1200 */
    uint8_t *d = mock_file + 0x1200;
    const struct {
        int64_t tag;
        uint64_t val;
    } rows[] = {
        {with_needed ? DLFCN_DT_NEEDED : DLFCN_DT_HASH, with_needed ? 1 : 0x1000},
        {DLFCN_DT_SYMTAB, 0x1020},
        {DLFCN_DT_STRTAB, 0x1080},
        {DLFCN_DT_STRSZ, 11},
        {DLFCN_DT_SYMENT, 24},
        {DLFCN_DT_RELA, 0x1100},
        {DLFCN_DT_RELASZ, 24},
        {DLFCN_DT_RELAENT, 24},
        {DLFCN_DT_NULL, 0}};
    for (unsigned i = 0; i < 9; ++i) {
        put64(d + i * 16, (uint64_t)rows[i].tag);
        put64(d + i * 16 + 8, rows[i].val);
    }
    /* Sentinel byte at code offset 0x200 */
    mock_file[0x200] = 0xc3;
}

int main(void)
{
    build_plugin(DLFCN_PF_R | DLFCN_PF_X, false, false, DLFCN_R_RELATIVE, 4096);
    void *h = dlopen("/tmp/plugin.so", RTLD_NOW | RTLD_LOCAL);
    assert(h != NULL && dlerror() == NULL);
    assert(last_exec_prot == (UOS_READ | UOS_PROT_EXEC) && last_ro_prot == UOS_READ);
    void *sym = dlsym(h, "plugin_fn");
    assert(sym != NULL && *(uint8_t *)sym == 0xc3);
    struct dl_handle *dh = h;
    uint64_t reloc = 0;
    memcpy(&reloc, (const uint8_t *)dh->data_base + 0x1000, 8);
    assert(reloc == (uint64_t)(uintptr_t)sym);
    assert(dlsym(h, "missing_sym") == NULL && dlerror() != NULL);
    void *h2 = dlopen("/tmp/plugin.so", RTLD_NOW | RTLD_LOCAL);
    assert(h2 == h && dlclose(h2) == 0 && unmap_count == 0);
    assert(dlclose(h) == 0 && unmap_count == 2);
    assert(dlclose(h) == -1 && dlerror() != NULL);
    assert(dlopen("/tmp/plugin.so", RTLD_GLOBAL | RTLD_NOW) == NULL && dlerror() != NULL);

    build_plugin(DLFCN_PF_R | DLFCN_PF_W | DLFCN_PF_X, false, false, DLFCN_R_RELATIVE, 4096);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "unsafe"));
    build_plugin(DLFCN_PF_R | DLFCN_PF_X, true, false, DLFCN_R_RELATIVE, 4096);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "PT_INTERP"));
    build_plugin(DLFCN_PF_R | DLFCN_PF_X, false, true, DLFCN_R_RELATIVE, 4096);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "dependency"));
    build_plugin(DLFCN_PF_R | DLFCN_PF_X, false, false, 99u, 4096);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "relocation"));
    build_plugin(DLFCN_PF_R | DLFCN_PF_X, false, false, DLFCN_R_RELATIVE, DLFCN_JIT_MAX + 4096);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "overlapping"));
    /* Oversized single RX segment exceeding DLFCN_JIT_MAX. */
    put16(mock_file + 56, 2);
    uint8_t *dyn_only = mock_file + 64 + 56;
    put32(dyn_only + 0, DLFCN_PT_DYNAMIC);
    put32(dyn_only + 4, DLFCN_PF_R);
    put64(dyn_only + 8, 0x1200);
    put64(dyn_only + 16, 0x1200);
    put64(dyn_only + 32, 16 * 10);
    put64(dyn_only + 40, 16 * 10);
    assert(dlopen("/tmp/plugin.so", RTLD_NOW) == NULL && strstr(dlerror(), "W^X"));
    puts(
        "PASS: dlfcn loads ET_DYN plugins, applies RELATIVE relocations, seals RX/RO, refcounts and rejects unsafe ELFs.");
    return 0;
}
