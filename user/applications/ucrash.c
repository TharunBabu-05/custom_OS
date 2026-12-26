#include "native_dev.h"
#include "elf_symbols.h"
#include <stdlib.h>
#include <string.h>

enum { CORE_LIMIT = 65536, SYMBOL_LIMIT = 8 * 1024 * 1024, CORE_FRAMES = 16 };

struct dump {
    struct blob file;
    const unsigned char *status, *details, *names;
    size_t names_bytes;
    char path[DEV_PATH];
    unsigned frames, segments;
};

static bool notes(struct dump *d, struct blob b)
{
    for (uint64_t offset = 0; offset < b.size;) {
        const unsigned char *note = at(b, offset, 12);
        if (!note) { return false; }
        uint64_t names = le(note, 4), bytes = le(note + 4, 4), type = le(note + 8, 4);
        uint64_t body = offset + 12 + ((names + 3) & ~UINT64_C(3));
        const unsigned char *data = at(b, body, (bytes + 3) & ~UINT64_C(3));
        if (!data) { return false; }
        if (names == 5 && !memcmp(note + 12, "CORE", 5) && type == 1) {
            if (d->status || bytes < 392) { return false; }
            d->status = data;
        }
        if (names == 6 && !memcmp(note + 12, "OurOS", 6)) {
            if (type == 0x4f530001) {
                if (d->details || bytes < 40 || (bytes - 32) % 8 || (bytes - 32) / 8 > CORE_FRAMES) { return false; }
                d->details = data;
                d->frames = (unsigned)(bytes - 32) / 8;
            } else if (type == 0x4f530003 && bytes && !data[bytes - 1]) {
                d->names = data;
                d->names_bytes = (size_t)bytes;
            } else if (type == 0x4f530002 && bytes > 1 && bytes <= sizeof(d->path) && data[0] == '/' &&
                       !data[bytes - 1]) {
                uint64_t i = 0;
                while (i < bytes - 1 && data[i] >= ' ' && data[i] <= '~') { ++i; }
                if (i == bytes - 1) { memcpy(d->path, data, (size_t)bytes); }
            }
        }
        offset = body + ((bytes + 3) & ~UINT64_C(3));
    }
    return true;
}

static const unsigned char *phdr(const struct dump *d, unsigned i)
{ return at(d->file, le(d->file.data + 32, 8) + (uint64_t)i * 56, 56); }

static bool parse(struct dump *d)
{
    const unsigned char *h = at(d->file, 0, 64);
    if (!h || memcmp(h, "\177ELF\2\1\1", 7) || le(h + 16, 2) != 4 || le(h + 18, 2) != 183 || le(h + 52, 2) != 64 ||
        le(h + 54, 2) != 56) {
        return false;
    }
    d->segments = (unsigned)le(h + 56, 2);
    if (!d->segments || !at(d->file, le(h + 32, 8), 56ULL * d->segments)) { return false; }
    for (unsigned i = 0; i < d->segments; ++i) {
        const unsigned char *p = phdr(d, i);
        uint64_t kind = le(p, 4), bytes = le(p + 32, 8), size = le(p + 40, 8), va = le(p + 16, 8);
        const unsigned char *data = at(d->file, le(p + 8, 8), bytes);
        if (!data || (kind == 1 && (bytes > size || size > UINT64_MAX - va))) { return false; }
        if (kind == 4 && !notes(d, (struct blob){data, (size_t)bytes})) { return false; }
    }
    return d->status && d->details;
}

static void summary(const struct dump *d)
{
    uint64_t esr = le(d->details, 8);
    unsigned ec = (unsigned)(esr >> 26) & 63, fsc = (unsigned)esr & 63;
    const char *kind = ec == 0x24 || ec == 0x25 ? "data abort"
        : ec == 0x20 || ec == 0x21              ? "instruction abort"
        : ec == 0x3c                            ? "BRK"
        : ec == 0                               ? "unknown instruction"
                                                : "exception";
    const char *fault = (fsc & 60) == 4 ? "translation"
        : (fsc & 60) == 8               ? "access flag"
        : (fsc & 60) == 12              ? "permission"
        : fsc == 0x21                   ? "alignment"
                                        : "other";
    printf(
        "AArch64 core pid=%u %s\nESR_EL1=0x%llx EC=0x%x (%s) FAR_EL1=0x%llx vector=%llu\n",
        (unsigned)le(d->status + 32, 4), d->path, (unsigned long long)esr, ec, kind,
        (unsigned long long)le(d->details + 8, 8), (unsigned long long)le(d->details + 16, 8));
    if (ec >= 0x20 && ec <= 0x25 && ec != 0x22 && ec != 0x23) {
        printf(
            "FSC=0x%x %s level=%u FAR=%s%s\n", fsc, fault, fsc & 3, (esr & 0x400) ? "invalid" : "valid",
            ec >= 0x24 ? ((esr & 0x40) ? " write" : " read") : "");
    }
}
static void regs(const struct dump *d)
{
    for (unsigned i = 0; i < 31; ++i) {
        printf("x%u=0x%016llx%s", i, (unsigned long long)le(d->status + 112 + 8 * i, 8), i % 3 == 2 ? "\n" : " ");
    }
    printf(
        "\nsp=0x%llx pc=0x%llx pstate=0x%llx\n", (unsigned long long)le(d->status + 360, 8),
        (unsigned long long)le(d->status + 368, 8), (unsigned long long)le(d->status + 376, 8));
}
static void backtrace(const struct dump *d, struct blob syms)
{
    uint64_t bias = le(d->details + 24, 8);
    for (unsigned i = 0; i < d->frames; ++i) {
        uint64_t pc = le(d->details + 32 + 8 * i, 8);
        struct symbol sym = pc >= bias ? find_symbol(syms, pc - bias) : (struct symbol){0};
        printf("#%u 0x%llx", i, (unsigned long long)pc);
        if (sym.name) {
            printf(" %s+0x%llx", (const char *)sym.name, (unsigned long long)sym.delta);
        } else if (d->names) {
            /* The kernel named its own frames when it saved the core. */
            const char *name = (const char *)d->names;
            for (unsigned skip = i; skip && name < (const char *)d->names + d->names_bytes; --skip) {
                name += strlen(name) + 1;
            }
            if (name < (const char *)d->names + d->names_bytes && *name) { printf(" %s", name); }
        }
        uos_puts("\n");
    }
}
static void maps(const struct dump *d)
{
    uos_puts("Recorded memory mappings\n");
    for (unsigned i = 0; i < d->segments; ++i) {
        const unsigned char *p = phdr(d, i);
        if (le(p, 4) != 1) { continue; }
        uint64_t start = le(p + 16, 8), flags = le(p + 4, 4);
        printf(
            "0x%llx-0x%llx %c%c%c file offset=0x%llx bytes=%llu\n", (unsigned long long)start,
            (unsigned long long)(start + le(p + 40, 8)), flags & 4 ? 'r' : '-', flags & 2 ? 'w' : '-',
            flags & 1 ? 'x' : '-', (unsigned long long)le(p + 8, 8), (unsigned long long)le(p + 32, 8));
    }
}
/* mem=ADDRESS or mem=xN: 64 bytes of recorded memory at that address. */
static bool memory(const struct dump *d, const char *where)
{
    uint64_t address = 0;
    if (where[0] == 'x' && where[1] >= '0' && where[1] <= '9') {
        unsigned n = (unsigned)strtoul(where + 1, NULL, 10);
        if (n > 30) { return false; }
        address = le(d->status + 112 + 8 * n, 8);
    } else {
        char *end;
        address = strtoull(where, &end, 16);
        if (end == where || *end) { return false; }
    }
    for (unsigned i = 0; i < d->segments; ++i) {
        const unsigned char *p = phdr(d, i);
        uint64_t start = le(p + 16, 8), bytes = le(p + 32, 8);
        if (le(p, 4) != 1 || address < start || address - start >= bytes) { continue; }
        uint64_t n = bytes - (address - start) < 64 ? bytes - (address - start) : 64;
        const unsigned char *data = at(d->file, le(p + 8, 8) + (address - start), (size_t)n);
        if (!data) { return false; }
        for (uint64_t row = 0; row < n; row += 16) {
            printf("0x%llx:", (unsigned long long)(address + row));
            for (uint64_t j = row; j < row + 16 && j < n; ++j) { printf(" %02x", data[j]); }
            uos_puts("  ");
            for (uint64_t j = row; j < row + 16 && j < n; ++j) {
                char c = data[j] >= 32 && data[j] < 127 ? (char)data[j] : '.';
                uos_write(&c, 1);
            }
            uos_puts("\n");
        }
        return true;
    }
    printf("0x%llx is not in the recorded memory\n", (unsigned long long)address);
    return true;
}
static bool report(const char *command, const struct dump *d, struct blob syms)
{
    if (!strncmp(command, "mem=", 4)) { return memory(d, command + 4); }
    bool all = !strcmp(command, "all");
    if (all || !strcmp(command, "summary")) {
        summary(d);
    } else if (!strcmp(command, "regs")) {
        regs(d);
    } else if (!strcmp(command, "bt")) {
        backtrace(d, syms);
    } else if (!strcmp(command, "maps")) {
        maps(d);
    } else {
        return false;
    }
    if (all) {
        regs(d);
        backtrace(d, syms);
        maps(d);
    }
    return true;
}
static unsigned char *load_file(const char *path, size_t limit, struct blob *out)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return NULL; }
    struct uos_file_info info;
    unsigned char *data =
        uos_fstat((uint64_t)fd, &info) || !info.bytes || info.bytes > limit ? NULL : malloc((size_t)info.bytes);
    size_t used = 0;
    while (data && used < info.bytes) {
        size_t bytes = (size_t)info.bytes - used;
        if (bytes > 512) { bytes = 512; }
        int64_t n = uos_read((uint64_t)fd, data + used, bytes);
        if (n <= 0 || (uint64_t)n > bytes) {
            free(data);
            data = NULL;
            break;
        }
        used += (size_t)n;
    }
    (void)uos_close((uint64_t)fd);
    if (data) { *out = (struct blob){data, used}; }
    return data;
}
static void map_symbols(const char *path, struct blob *out)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return; }
    struct uos_file_info info;
    if (!uos_fstat((uint64_t)fd, &info) && info.bytes && info.bytes <= SYMBOL_LIMIT) {
        int64_t mapping = uos_mmap(NULL, (size_t)info.bytes, UOS_READ, UOS_MAP_PRIVATE, (uint64_t)fd, 0);
        if (mapping > 0) { *out = (struct blob){(const unsigned char *)(uintptr_t)mapping, (size_t)info.bytes}; }
    }
    (void)uos_close((uint64_t)fd);
}
int app_main(void)
{
    char path[DEV_PATH], symbol_path[DEV_PATH] = {0}, command[24] = "all";
    int64_t argc = uos_argc();
    if (argc < 2 || argc > 4 || uos_arg(1, path, sizeof(path)) <= 0 ||
        (argc >= 3 && uos_arg(2, command, sizeof(command)) <= 0) ||
        (argc == 4 && uos_arg(3, symbol_path, sizeof(symbol_path)) <= 0)) {
        uos_puts("Usage: ucrash CORE [all|summary|regs|bt|maps|mem=ADDRESS|mem=xN|-i [SYMBOLS.ELF|FILE.SYM]]\n");
        return 2;
    }
    struct dump d = {0};
    void *core = load_file(path, CORE_LIMIT, &d.file);
    if (!core || !parse(&d)) {
        free(core);
        uos_puts("ucrash: invalid AArch64 core\n");
        return 1;
    }
    if (!symbol_path[0]) {
        memcpy(symbol_path, d.path, sizeof(symbol_path));
        char *dot = strrchr(symbol_path, '.');
        if (dot && dot - symbol_path <= (ptrdiff_t)sizeof(symbol_path) - 5) { memcpy(dot, ".SYM", 5); }
    }
    struct blob syms = {0};
    if (symbol_path[0]) { map_symbols(symbol_path, &syms); }
    int result = 0;
    if (!strcmp(command, "-i")) {
        summary(&d);
        uos_puts("summary | regs | bt | maps | mem=ADDRESS | mem=xN | all | quit\n");
        for (;;) {
            uos_puts("ucrash> ");
            if (uos_readline(command, sizeof(command)) < 0 || !strcmp(command, "quit")) { break; }
            if (!report(command, &d, syms)) { uos_puts("ucrash: unknown command\n"); }
        }
    } else if (!report(command, &d, syms)) {
        result = 2;
    }
    if (syms.data) { (void)uos_munmap((void *)syms.data, syms.size); }
    free(core);
    return result;
}
