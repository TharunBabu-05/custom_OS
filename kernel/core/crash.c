#include "crash.h"
#include "console.h"
#include "hardening.h"
#include "pac.h"
#include "crypto.h"
#include "flight.h"
#include "memory.h"
#include "vfs.h"
#include <string.h>

enum { FRAMES = 16, STACK_BYTES = 4096, SYMBOL_BYTES = 65536, NOTE_OFFSET = 176, CORE_HEADER = 4096, MARKERS = 8 };
static const uint64_t seal = 0x4f55524f53435241ULL;
static const char summary_path[] = "/data/last-crash.bin";
static const uint64_t summary_version = 0x4f55524352415331ULL;
struct crash_summary {
    uint64_t version, pc, esr, pid;
    uint32_t count, user;
    char component[RAMFS_PATH_MAX];
    struct flight_marker markers[MARKERS];
    uint64_t checksum;
};
static struct snapshot {
    uint64_t magic, hash;
    struct exception_frame frame;
    uint64_t sp, stack_address, bias, pid;
    uint64_t pcs[FRAMES];
    unsigned count, stack_bytes;
    bool user;
    char path[RAMFS_PATH_MAX];
    unsigned char stack[STACK_BYTES];
    struct crash_summary summary;
} pending __attribute__((section(".crash_retained"), aligned(64)));
extern const unsigned char __crash_symbols[], __crash_symbols_end[];
extern const unsigned char __stack_bottom[], __stack_top[];
static bool enabled, attempted;
static unsigned char symbols[SYMBOL_BYTES], core[CORE_HEADER + STACK_BYTES];

void crash_enable(bool value)
{
    enabled = value;
    attempted = false;
}
bool crash_enabled(void) { return enabled; }

static uint64_t fingerprint(void)
{
    const unsigned char *p = (const void *)&pending.frame;
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < sizeof(pending) - offsetof(struct snapshot, frame); ++i) {
        hash = (hash ^ p[i]) * 1099511628211ULL;
    }
    return hash;
}

static bool valid(void)
{
    return pending.magic == seal && pending.count && pending.count <= FRAMES && pending.stack_bytes <= STACK_BYTES &&
        pending.hash == fingerprint();
}

static uint64_t summary_checksum(const struct crash_summary *summary)
{
    const unsigned char *p = (const void *)summary;
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < offsetof(struct crash_summary, checksum); ++i) { hash = (hash ^ p[i]) * 1099511628211ULL; }
    return hash;
}

static void capture(
    const struct exception_frame *f, uint64_t sp, uint64_t low, uint64_t top, const char *path, uint64_t bias,
    uint64_t pid, crash_read read, void *ctx)
{
    pending.magic = 0;
    memset(&pending.frame, 0, sizeof(pending) - offsetof(struct snapshot, frame));
    pending.frame = *f;
    pending.sp = sp;
    pending.bias = bias;
    pending.pid = pid;
    pending.user = path != NULL;
    for (unsigned i = 0; path && path[i] && i + 1 < sizeof(pending.path); ++i) { pending.path[i] = path[i]; }
    pending.pcs[pending.count++] = f->elr;
    struct crash_summary *summary = &pending.summary;
    summary->version = summary_version;
    summary->pc = f->elr;
    summary->esr = f->esr;
    summary->user = path != NULL;
    summary->pid = pid;
    memcpy(summary->component, path ? pending.path : "kernel", path ? sizeof(pending.path) : sizeof("kernel"));
    summary->count = flight_recent(summary->markers, MARKERS);
    summary->checksum = summary_checksum(summary);
    if (sp >= low && sp < top && top - low >= 16) {
        uint64_t fp = f->x[29];
        while (pending.count < FRAMES && fp >= sp && fp <= top - 16 && !(fp & 15)) {
            uint64_t record[2];
            if (!read(ctx, fp, record, sizeof(record)) || pac_strip(record[1]) < 4) { break; }
            pending.pcs[pending.count++] = pac_strip(record[1]) - 4;
            if (record[0] <= fp) { break; }
            fp = record[0];
        }
        uint64_t address = sp & ~(PAGE_SIZE - 1);
        if (address >= low && top - address >= STACK_BYTES && read(ctx, address, pending.stack, STACK_BYTES)) {
            pending.stack_address = address;
            pending.stack_bytes = STACK_BYTES;
        }
    }
    pending.hash = fingerprint();
    __asm__ volatile("dmb sy" ::: "memory");
    pending.magic = seal;
    attempted = false;
}

static uint32_t u32(const unsigned char *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}
static uint64_t u64(const unsigned char *p)
{
    uint64_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static const char *symbol(const unsigned char *table, size_t bytes, uint64_t address, uint64_t *delta)
{
    if (bytes < 8 || !crypto_equal(table, "OSYM", 4)) { return NULL; }
    unsigned count = u32(table + 4);
    if (count > (bytes - 8) / 16) { return NULL; }
    unsigned low = 0, high = count;
    while (low < high) {
        unsigned mid = low + (high - low) / 2;
        if (u64(table + 8 + 16 * mid) <= address) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (!low) { return NULL; }
    const unsigned char *entry = table + 8 + 16 * (low - 1), *strings = table + 8 + 16 * count;
    uint64_t base = u64(entry);
    size_t names = bytes - (size_t)(strings - table), name = u32(entry + 12);
    if (address < base || address - base >= u32(entry + 8) || name >= names) { return NULL; }
    for (size_t i = name; i < names && i - name < 128; ++i) {
        if (strings[i] < 32 || strings[i] >= 127) {
            if (strings[i] || i == name) { return NULL; }
            *delta = address - base;
            return (const char *)strings + name;
        }
    }
    return NULL;
}

const char *crash_kernel_symbol(uint64_t address, uint64_t *delta)
{ return symbol(__crash_symbols, (size_t)(__crash_symbols_end - __crash_symbols), address, delta); }

static void trace(const unsigned char *table, size_t bytes)
{
    console_write(pending.user ? "EL0 crash " : "EL1 crash ");
    if (pending.user) {
        console_write(pending.path);
        console_write(" pid=");
        console_u64(pending.pid);
    }
    console_write("\n");
    for (unsigned i = 0; i < pending.count; ++i) {
        uint64_t pc = pending.pcs[i], delta;
        const char *name = pc >= pending.bias ? symbol(table, bytes, pc - pending.bias, &delta) : NULL;
        console_write("  #");
        console_u64(i);
        console_write(" ");
        console_hex(pc);
        if (name) {
            console_write(" ");
            console_write(name);
            console_putc('+');
            console_hex(delta);
        }
        console_write("\n");
    }
}

static bool kernel_read(void *context, uint64_t address, void *out, size_t bytes)
{
    (void)context;
    if (address < (uintptr_t)__stack_bottom || address > (uintptr_t)__stack_top ||
        bytes > (uintptr_t)__stack_top - address) {
        return false;
    }
    /* A stack dump reads redzones and dead frames on purpose. */
#ifdef OUROS_KASAN_FULL
    hardening_copy_raw(out, (const void *)(uintptr_t)address, bytes);
#else
    memcpy(out, (const void *)(uintptr_t)address, bytes);
#endif
    return true;
}

void crash_kernel(const struct exception_frame *f)
{
    capture(
        f, (uintptr_t)f + sizeof(*f), (uintptr_t)__stack_bottom, (uintptr_t)__stack_top, NULL, 0, 0, kernel_read, NULL);
    trace(__crash_symbols, (size_t)(__crash_symbols_end - __crash_symbols));
    /* Clean the dedicated retained record. The panic path never enters VFS. */
    for (uintptr_t p = (uintptr_t)&pending; p < (uintptr_t)&pending + sizeof(pending); p += 16) {
        __asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void crash_user(
    const struct exception_frame *f, uint64_t sp, uint64_t low, uint64_t top, const char *path, uint64_t bias,
    uint64_t pid, crash_read read, void *ctx)
{
    if (enabled && pending.magic != seal) { capture(f, sp, low, top, path, bias, pid, read, ctx); }
}

static size_t user_symbols(void)
{
    char path[RAMFS_PATH_MAX];
    size_t dot = 0, length = 0;
    for (; length + 1 < sizeof(path) && pending.path[length]; ++length) {
        path[length] = pending.path[length];
        if (path[length] == '/') {
            dot = 0;
        } else if (path[length] == '.') {
            dot = length;
        }
    }
    if (!dot || dot + 5 > sizeof(path)) { return 0; }
    memcpy(path + dot, ".SYM", 5);
    size_t count = 0;
    return vfs_read(path, 0, symbols, sizeof(symbols), &count) == FS_OK ? count : 0;
}

static void p16(unsigned char *p, uint16_t n) { memcpy(p, &n, sizeof(n)); }
static void p32(unsigned char *p, uint32_t n) { memcpy(p, &n, sizeof(n)); }
static void p64(unsigned char *p, uint64_t n) { memcpy(p, &n, sizeof(n)); }

static size_t build_core(void)
{
    memset(core, 0, sizeof(core));
    memcpy(core, "\177ELF\2\1\1", 7);
    p16(core + 16, 4);
    p16(core + 18, 183);
    p32(core + 20, 1);
    p64(core + 32, 64);
    p16(core + 52, 64);
    p16(core + 54, 56);
    p16(core + 56, pending.stack_bytes ? 2 : 1);
    unsigned char *note = core + NOTE_OFFSET;
    p32(core + 64, 4);
    p64(core + 72, NOTE_OFFSET);
    p32(note, 5);
    p32(note + 4, 392);
    p32(note + 8, 1);
    memcpy(note + 12, "CORE", 5);
    unsigned char *status = note + 20;
    p32(status, 11);
    p16(status + 12, 11);
    p32(status + 32, (uint32_t)pending.pid);
    for (unsigned i = 0; i < 31; ++i) { p64(status + 112 + 8 * i, pending.frame.x[i]); }
    p64(status + 360, pending.sp);
    p64(status + 368, pending.frame.elr);
    p64(status + 376, pending.frame.spsr);
    note = status + 392;
    p32(note, 6);
    p32(note + 4, 32 + 8 * pending.count);
    p32(note + 8, 0x4f530001);
    memcpy(note + 12, "OurOS", 6);
    unsigned char *details = note + 20;
    p64(details, pending.frame.esr);
    p64(details + 8, pending.frame.far);
    p64(details + 16, pending.frame.vector);
    p64(details + 24, pending.bias);
    for (unsigned i = 0; i < pending.count; ++i) { p64(details + 32 + 8 * i, pending.pcs[i]); }
    size_t end = (size_t)(details - core) + 32 + 8 * pending.count;
    if (pending.user) {
        size_t bytes = 1;
        while (pending.path[bytes - 1]) { ++bytes; }
        note = core + end;
        p32(note, 6);
        p32(note + 4, (uint32_t)bytes);
        p32(note + 8, 0x4f530002);
        memcpy(note + 12, "OurOS", 6);
        memcpy(note + 20, pending.path, bytes);
        end += 20 + ((bytes + 3) & ~(size_t)3);
    }
    p64(core + 96, end - NOTE_OFFSET);
    p64(core + 112, 4);
    if (!pending.stack_bytes) { return end; }
    unsigned char *load = core + 120;
    p32(load, 1);
    p32(load + 4, 6);
    p64(load + 8, CORE_HEADER);
    p64(load + 16, pending.stack_address);
    p64(load + 32, pending.stack_bytes);
    p64(load + 40, pending.stack_bytes);
    p64(load + 48, PAGE_SIZE);
    memcpy(core + CORE_HEADER, pending.stack, pending.stack_bytes);
    return CORE_HEADER + pending.stack_bytes;
}

void crash_service(void)
{
    if (!enabled || attempted || pending.magic != seal || !vfs_data_mounted() || vfs_read_only(summary_path)) {
        return;
    }
    attempted = true;
    if (!valid()) {
        pending.magic = 0;
        return;
    }
    if (pending.user) {
        size_t size = user_symbols();
        trace(symbols, size);
    } else {
        trace(__crash_symbols, (size_t)(__crash_symbols_end - __crash_symbols));
    }
    if (vfs_write(summary_path, &pending.summary, sizeof(pending.summary)) == FS_OK && vfs_data_sync() == FS_OK) {
        console_write("Crash summary saved. Use crashinfo after mounting /data.\n");
    } else {
        console_write("Crash summary storage unavailable.\n");
    }
    size_t size = build_core();
    const char *path = pending.user ? "/data/user.core" : "/data/kernel.core";
    if (vfs_write(path, core, size) == FS_OK && vfs_data_sync() == FS_OK) {
        console_write("ELF core saved to ");
        console_write(path);
        console_write("\n");
        pending.magic = 0;
    } else {
        console_write("Crash core retained in RAM. Use crashsave to retry.\n");
    }
    crypto_wipe(core, sizeof(core));
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void crash_info(void)
{
    struct crash_summary summary;
    size_t bytes = 0;
    if (vfs_read(summary_path, 0, &summary, sizeof(summary), &bytes) != FS_OK || bytes != sizeof(summary) ||
        summary.version != summary_version || summary.count > MARKERS || summary.user > 1 ||
        summary.component[sizeof(summary.component) - 1] || summary.checksum != summary_checksum(&summary)) {
        console_write("No valid persisted crash summary. Mount /data to read it.\n");
        return;
    }
    for (unsigned i = 0; summary.component[i]; ++i) {
        if ((unsigned char)summary.component[i] < 32 || (unsigned char)summary.component[i] >= 127) {
            summary.component[i] = '?';
        }
    }
    console_write("Crash summary v1 component=");
    console_write(summary.component);
    console_write(" pid=");
    console_u64(summary.pid);
    console_write(" pc=");
    console_hex(summary.pc);
    console_write(" esr=");
    console_hex(summary.esr);
    console_write("\n");
    for (unsigned i = 0; i < summary.count; ++i) {
        const struct flight_marker *marker = &summary.markers[i];
        console_write("Crash marker cpu=");
        console_u64(marker->cpu);
        console_write(" tick=");
        console_u64(marker->tick);
        console_write(" kind=");
        console_u64(marker->kind);
        console_write(" code=");
        console_u64(marker->code);
        console_write(" value=");
        console_hex(marker->value);
        console_write("\n");
    }
}

bool crash_command(const char *line)
{
    if (same(line, "crash on")) {
        crash_enable(true);
        console_write("Persistent crash capture enabled.\n");
    } else if (same(line, "crash off")) {
        crash_enable(false);
        console_write("Persistent crash capture disabled.\n");
    } else if (same(line, "crashinfo")) {
        crash_info();
    } else if (same(line, "crashsave")) {
        if (!valid()) {
            console_write("No pending crash core.\n");
        } else {
            crash_enable(true);
            crash_service();
        }
    } else {
        return false;
    }
    return true;
}
