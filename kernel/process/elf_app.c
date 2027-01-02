/* Original narrow static-executable loader policy. File fields follow the
 * ELF gABI and Arm AAELF64 (https://github.com/ARM-software/abi-aa/aaelf64).
 * All untrusted file reads are byte-based, bounded before access; no packed
 * host structs, host alignment assumptions or untrusted pointer arithmetic. */
#include "elf_app.h"
#include <stdbool.h>
#ifdef OUROS_KERNEL_EXEC_VERIFY
#include "attest.h"
#include "crypto.h"
#include "ecdsa.h"
#ifdef OUROS_EXEC_KEY_HEADER
#include "execution-keys.h"
#else
static const unsigned char exec_keys[1][64] = {{0}};
enum { EXEC_KEYS = 0 };
#endif

unsigned exec_key_count(void) { return EXEC_KEYS; }

bool app_elf_authenticate(const void *image, size_t bytes, size_t *payload, unsigned char digest[32], bool *verified)
{
    static const char magic[] = "OUROSSG1", tag[] = "OurOS signed ELF v1";
    const unsigned char *p = image, *trailer = NULL;
    *verified = false;
    if (bytes >= 64 + APP_ELF_SIGNATURE_BYTES &&
        crypto_equal(p + bytes - APP_ELF_SIGNATURE_BYTES, magic, sizeof(magic) - 1)) {
        bytes -= APP_ELF_SIGNATURE_BYTES;
        trailer = p + bytes;
    }
    if (bytes < 64 || bytes > APP_ELF_MAX_BYTES || (!trailer && exec_signature_required())) { return false; }
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, p, bytes);
    sha256_final(&hash, digest);
    if (trailer) {
        unsigned char signed_hash[32], id[32];
        sha256_init(&hash);
        sha256_update(&hash, tag, sizeof(tag) - 1);
        sha256_update(&hash, digest, 32);
        sha256_final(&hash, signed_hash);
        for (unsigned i = 0; i < exec_key_count(); ++i) {
            sha256_init(&hash);
            sha256_update(&hash, exec_keys[i], 64);
            sha256_final(&hash, id);
            if (crypto_equal(id, trailer + 8, 32) &&
                ecdsa_p256_verify(exec_keys[i], signed_hash, trailer + 40, trailer + 72)) {
                *verified = true;
                break;
            }
        }
        if (!*verified) { return false; }
    }
    *payload = bytes;
    return true;
}
#endif
static uint16_t u16(const unsigned char *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t u32(const unsigned char *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }
static bool file_range(uint64_t at, uint64_t n, size_t bytes) { return at <= bytes && n <= bytes - at; }
static uint64_t rounded(uint64_t n) { return (n + APP_PAGE_BYTES - 1) & ~(uint64_t)(APP_PAGE_BYTES - 1); }
bool app_elf_pie(const void *image, size_t bytes)
{ return image && bytes >= 64 && u16((const unsigned char *)image + 16) == 3; }

bool app_elf_machine(const void *image, size_t bytes, uint16_t *machine_out)
{
    if (!image || !machine_out || bytes < 64 || bytes > APP_ELF_MAX_BYTES) { return false; }
    const unsigned char *p = image;
    uint16_t type = u16(p + 16);
    if (p[0] != 0x7f || p[1] != 'E' || p[2] != 'L' || p[3] != 'F' || p[4] != 2 || p[5] != 1 || p[6] != 1 || p[7] ||
        p[8] || (type != 2 && type != 3) || u32(p + 20) != 1 || u16(p + 52) != 64 || u16(p + 54) != 56) {
        return false;
    }
    for (unsigned i = 9; i < 16; ++i) {
        if (p[i]) { return false; }
    }
    uint64_t at = u64(p + 32);
    unsigned count = u16(p + 56);
    if (!count || count > 32 || at < 64 || !file_range(at, (uint64_t)count * 56, bytes)) { return false; }
    *machine_out = u16(p + 18);
    return true;
}
enum app_elf_result
app_elf_plan_at(const void *image, size_t bytes, uint64_t bias, bool library, struct app_image_plan *out)
{
    if (!image || !out) { return APP_ELF_ARGUMENT; }
    if (bytes < 64 || bytes > APP_ELF_MAX_BYTES) { return APP_ELF_BOUNDS; }
    const unsigned char *p = image;
    bool pie = app_elf_pie(image, bytes);
#if defined(__riscv) && __riscv_xlen == 64
    if (u32(p + 48) & ~1u) { return APP_ELF_UNSUPPORTED; }
    const unsigned machine = 243, entry_align = 2;
#elif defined(__x86_64__) && !__STDC_HOSTED__
    if (u32(p + 48)) { return APP_ELF_UNSUPPORTED; }
    const unsigned machine = 62, entry_align = 1;
#else
    if (u32(p + 48)) { return APP_ELF_FORMAT; }
    const unsigned machine = 183, entry_align = 4;
#endif
    if (p[0] != 0x7f || p[1] != 'E' || p[2] != 'L' || p[3] != 'F' || p[4] != 2 || p[5] != 1 || p[6] != 1 || p[7] ||
        p[8] || (!pie && u16(p + 16) != 2) || u16(p + 18) != machine || u32(p + 20) != 1 || u16(p + 52) != 64 ||
        u16(p + 54) != 56) {
        return APP_ELF_FORMAT;
    }
    for (unsigned i = 9; i < 16; ++i) {
        if (p[i]) { return APP_ELF_FORMAT; }
    }
    uint64_t at = u64(p + 32);
    unsigned count = u16(p + 56);
    if (!count || count > 32 || at < 64 || !file_range(at, (uint64_t)count * 56, bytes)) { return APP_ELF_BOUNDS; }
    if (!pie) { bias = 0; }
    uint64_t entry = u64(p + 24);
    if ((pie &&
         (bias < APP_LARGE_BASE || bias - APP_LARGE_BASE >= APP_IMAGE_BYTES || bias % APP_PAGE_BYTES ||
          entry >= APP_IMAGE_BYTES)) ||
        (library && !pie)) {
        return APP_ELF_BOUNDS;
    }
    struct app_image_plan plan = {.entry = entry + bias, .end = pie ? bias : APP_VA_BASE, .bias = bias};
    bool executable_entry = false;
    if (plan.entry & (entry_align - 1)) { return APP_ELF_ENTRY; }
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *h = p + (size_t)at + i * 56;
        uint32_t type = u32(h), flags = u32(h + 4);
        uint64_t offset = u64(h + 8), va = u64(h + 16), filesz = u64(h + 32), memsz = u64(h + 40), align = u64(h + 48);
        if (type == 0) { continue; } /* PT_NULL */
        if (type == 6) { /* PT_PHDR: metadata only; never a second copy. */
            if (!file_range(offset, filesz, bytes) || filesz > memsz) { return APP_ELF_BOUNDS; }
            continue;
        }
        if (type == 0x6474e551) { /* PT_GNU_STACK: stack policy is fixed RW/NX. */
            if (flags != (APP_PF_R | APP_PF_W) || filesz || memsz) { return APP_ELF_UNSUPPORTED; }
            continue;
        }
        if (type == 2) {
            if (!pie || plan.dynamic_bytes || !filesz || filesz != memsz || filesz % 16 || filesz > UINT32_MAX ||
                va >= APP_IMAGE_BYTES || !file_range(offset, filesz, bytes)) {
                return APP_ELF_UNSUPPORTED;
            }
            plan.dynamic = bias + va;
            plan.dynamic_bytes = (unsigned)filesz;
            continue;
        }
        if (type == 3) {
            if (!pie || library || plan.interpreter_bytes || filesz < 2 || filesz > 64 || filesz != memsz ||
                !file_range(offset, filesz, bytes) || p[offset + filesz - 1]) {
                return APP_ELF_UNSUPPORTED;
            }
            plan.interpreter = offset;
            plan.interpreter_bytes = (unsigned)filesz;
            continue;
        }
        if (type == 0x6474e552 && pie) { continue; }
        if (type != 1) { return APP_ELF_UNSUPPORTED; }
        if (plan.count == APP_ELF_MAX_SEGMENTS) { return APP_ELF_SEGMENT; }
        if (flags != APP_PF_R && flags != (APP_PF_R | APP_PF_X) && flags != (APP_PF_R | APP_PF_W)) {
            return APP_ELF_SEGMENT;
        }
        if (!memsz && !filesz) { continue; }
        if (pie) {
            if (va >= APP_IMAGE_BYTES) { return APP_ELF_SEGMENT; }
            va += bias;
        }
        uint64_t base = va >= APP_LARGE_BASE ? APP_LARGE_BASE : APP_VA_BASE;
        uint64_t span = base == APP_LARGE_BASE ? APP_IMAGE_BYTES : APP_LEGACY_IMAGE_PAGES * APP_PAGE_BYTES;
        if (!memsz || filesz > memsz || va < base || va - base >= span || memsz > span - (va - base) ||
            (va & (APP_PAGE_BYTES - 1))) {
            return APP_ELF_SEGMENT;
        }
        if (!file_range(offset, filesz, bytes)) { return APP_ELF_BOUNDS; }
        if (align > APP_PAGE_BYTES ||
            (align > 1 && ((align & (align - 1)) || (va & (align - 1)) != (offset & (align - 1))))) {
            return APP_ELF_SEGMENT;
        }
        uint64_t end = va + rounded(memsz);
        for (unsigned j = 0; j < plan.count; ++j) {
            const struct app_segment *s = &plan.segments[j];
            uint64_t prior_end = s->vaddr + rounded(s->memsz);
            if (va < prior_end && s->vaddr < end) { return APP_ELF_SEGMENT; }
        }
        if ((flags & APP_PF_X) && plan.entry >= va && plan.entry - va < filesz) { executable_entry = true; }
        if (end > plan.end) { plan.end = end; }
        plan.segments[plan.count++] = (struct app_segment){va, offset, filesz, memsz, flags};
    }
    if (!plan.count || (!library && !executable_entry)) { return APP_ELF_ENTRY; }
    if (plan.dynamic_bytes && !app_elf_file_at(p, &plan, plan.dynamic, plan.dynamic_bytes)) { return APP_ELF_BOUNDS; }
    /* Stable ordering simplifies mapping and deterministic validation/tests. */
    for (unsigned i = 1; i < plan.count; ++i) {
        struct app_segment s = plan.segments[i];
        unsigned j = i;
        while (j && plan.segments[j - 1].vaddr > s.vaddr) {
            plan.segments[j] = plan.segments[j - 1];
            --j;
        }
        plan.segments[j] = s;
    }
    *out = plan;
    return APP_ELF_OK;
}
enum app_elf_result app_elf_plan(const void *image, size_t bytes, struct app_image_plan *out)
{ return app_elf_plan_at(image, bytes, APP_LARGE_BASE, false, out); }

const unsigned char *
app_elf_file_at(const unsigned char *image, const struct app_image_plan *plan, uint64_t address, uint64_t bytes)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct app_segment *s = &plan->segments[i];
        if (address >= s->vaddr && address - s->vaddr <= s->filesz && bytes <= s->filesz - (address - s->vaddr)) {
            return image + s->offset + address - s->vaddr;
        }
    }
    return NULL;
}
bool app_elf_writable(const struct app_image_plan *plan, uint64_t address, uint64_t bytes)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct app_segment *s = &plan->segments[i];
        if ((s->flags & APP_PF_W) && address >= s->vaddr && address - s->vaddr <= s->memsz &&
            bytes <= s->memsz - (address - s->vaddr)) {
            return true;
        }
    }
    return false;
}
bool app_elf_dynamic(const unsigned char *image, const struct app_image_plan *plan, struct app_elf_dynamic *out)
{
    struct app_elf_dynamic d = {0};
    if (!plan->dynamic_bytes) {
        *out = d;
        return true;
    }
    const unsigned char *table = app_elf_file_at(image, plan, plan->dynamic, plan->dynamic_bytes);
    if (!table) { return false; }
    bool ended = false;
    for (unsigned i = 0; i < plan->dynamic_bytes; i += 16) {
        uint64_t tag = u64(table + i), value = u64(table + i + 8);
        if (!tag) {
            ended = true;
            break;
        }
        switch (tag) {
            case 1: /* DT_NEEDED */
                if (d.needed_count == sizeof(d.needed) / sizeof(d.needed[0]) || value > UINT32_MAX) { return false; }
                d.needed[d.needed_count++] = (uint32_t)value;
                break;
            case 2: d.plt_bytes = value; break; /* DT_PLTRELSZ */
            case 4: d.hash = value; break;
            case 5: d.strings = value; break;
            case 6: d.symbols = value; break;
            case 7: d.rela = value; break;
            case 8: d.rela_bytes = value; break;
            case 9:
                if (value != 24) { return false; }
                break;
            case 10:
                if (value > UINT32_MAX) { return false; }
                d.string_bytes = (uint32_t)value;
                break;
            case 11:
                if (value != 24) { return false; }
                break;
            case 20:
                if (value != 7) { return false; }
                break; /* PLT uses RELA. */
            case 23: d.plt = value; break;
            case 30:
                if (value & 4) { return false; }
                break; /* DT_TEXTREL flag */
            case 3:
            case 14:
            case 16:
            case 21:
            case 24: /* GOT, SONAME, SYMBOLIC, DEBUG, BIND_NOW */
            case 0x6ffffef5:
            case 0x6ffffff9:
            case 0x6ffffffb: /* GNU_HASH, RELACOUNT, FLAGS_1 */ break;
            default: return false;
        }
    }
    if (!ended || d.rela_bytes % 24 || d.plt_bytes % 24 || d.strings >= APP_IMAGE_BYTES ||
        d.symbols >= APP_IMAGE_BYTES || d.hash >= APP_IMAGE_BYTES || d.rela >= APP_IMAGE_BYTES ||
        d.plt >= APP_IMAGE_BYTES ||
        (d.string_bytes && (!d.strings || !app_elf_file_at(image, plan, plan->bias + d.strings, d.string_bytes))) ||
        (d.rela_bytes && (!d.rela || !app_elf_file_at(image, plan, plan->bias + d.rela, d.rela_bytes))) ||
        (d.plt_bytes && (!d.plt || !app_elf_file_at(image, plan, plan->bias + d.plt, d.plt_bytes)))) {
        return false;
    }
    *out = d;
    return true;
}
const char *app_elf_string(
    const unsigned char *image, const struct app_image_plan *plan, const struct app_elf_dynamic *d, uint64_t offset)
{
    if (offset >= d->string_bytes) { return NULL; }
    const unsigned char *str = app_elf_file_at(image, plan, plan->bias + d->strings + offset, d->string_bytes - offset);
    if (!str) { return NULL; }
    for (uint64_t i = 0; i < d->string_bytes - offset; ++i) {
        if (!str[i]) { return (const char *)str; }
    }
    return NULL;
}
static bool defined_symbol(const struct app_image_plan *plan, const unsigned char *symbol, uint64_t *value)
{
    uint64_t offset = u64(symbol + 8);
    if (!u16(symbol + 6) || offset >= APP_IMAGE_BYTES) { return false; }
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct app_segment *s = &plan->segments[i];
        uint64_t address = plan->bias + offset;
        if (address >= s->vaddr && address - s->vaddr < s->memsz) {
            *value = address;
            return true;
        }
    }
    return false;
}
bool app_elf_symbol(
    const unsigned char *image, const struct app_image_plan *plan, const struct app_elf_dynamic *d, const char *name,
    uint64_t *value)
{
    if (!d->hash || !d->symbols) { return false; }
    const unsigned char *head = app_elf_file_at(image, plan, plan->bias + d->hash, 8);
    if (!head) { return false; }
    uint32_t count = u32(head + 4);
    const unsigned char *symbols = app_elf_file_at(image, plan, plan->bias + d->symbols, (uint64_t)count * 24);
    if (!symbols) { return false; }
    for (uint32_t i = 1; i < count; ++i) {
        const unsigned char *symbol = symbols + (size_t)i * 24;
        unsigned bind = symbol[4] >> 4, type = symbol[4] & 15;
        if ((bind != 1 && bind != 2) || type > 2 || (symbol[5] & 3) > 1 || !u16(symbol + 6)) { continue; }
        const char *s = app_elf_string(image, plan, d, u32(symbol)), *n = name;
        if (!s) { return false; }
        while (*s && *s == *n) {
            ++s;
            ++n;
        }
        if (*s == *n) { return defined_symbol(plan, symbol, value); }
    }
    return false;
}
static bool relocate_table(
    const unsigned char *image, const struct app_image_plan *plan, const struct app_elf_dynamic *d, uint64_t offset,
    uint64_t bytes, app_elf_resolve resolve, app_elf_store store, void *context)
{
    if (!bytes) { return true; }
    const unsigned char *entries = app_elf_file_at(image, plan, plan->bias + offset, bytes);
    if (!entries) { return false; }
    for (uint64_t i = 0; i < bytes; i += 24) {
        const unsigned char *r = entries + i;
        uint64_t target = u64(r), info = u64(r + 8), addend = u64(r + 16), value = plan->bias;
        uint32_t sym = (uint32_t)(info >> 32), type = (uint32_t)info;
        if (!type) { continue; }
        if (target >= APP_IMAGE_BYTES || target % 8 || !app_elf_writable(plan, plan->bias + target, 8)) {
            return false;
        }
#if defined(__riscv) && __riscv_xlen == 64
        const unsigned relative = 3; /* R_RISCV_RELATIVE */
        bool symbolic = type == 2 || (type == 5 && !addend); /* R_RISCV_64, R_RISCV_JUMP_SLOT */
#elif defined(__x86_64__) && !__STDC_HOSTED__
        const unsigned relative = 8; /* R_X86_64_RELATIVE */
        bool symbolic = type == 1 || ((type == 6 || type == 7) && !addend);
#else
        const unsigned relative = 1027; /* R_AARCH64_RELATIVE */
        bool symbolic = type == 257 || type == 1025 || type == 1026; /* ABS64, GLOB_DAT, JUMP_SLOT */
#endif
        if (type == relative) {
            if (sym || addend >= APP_IMAGE_BYTES) { return false; }
#ifdef OUROS_RV64_SHARED_CORE
            /* RV64 SDK relocations must refer to a mapped image page. */
            bool mapped = false;
            uint64_t address = plan->bias + addend;
            for (unsigned segment = 0; segment < plan->count; ++segment) {
                const struct app_segment *s = &plan->segments[segment];
                mapped |= address >= s->vaddr && address - s->vaddr < rounded(s->memsz);
            }
            if (!mapped) { return false; }
#endif
        } else if (symbolic) {
            if (!sym || !d->symbols) { return false; }
#if (defined(__riscv) && __riscv_xlen == 64) || (defined(__x86_64__) && !__STDC_HOSTED__)
            const unsigned char *hash = d->hash ? app_elf_file_at(image, plan, plan->bias + d->hash, 8) : NULL;
            if (!hash || sym >= u32(hash + 4)) { return false; }
#endif
            const unsigned char *symbol =
                app_elf_file_at(image, plan, plan->bias + d->symbols + (uint64_t)sym * 24, 24);
            if (!symbol) { return false; }
            if (u16(symbol + 6)) {
                if (!defined_symbol(plan, symbol, &value)) { return false; }
            } else {
                const char *name = app_elf_string(image, plan, d, u32(symbol));
                if (!name) { return false; }
                if (!resolve || !resolve(context, name, &value)) {
                    if ((symbol[4] >> 4) != 2) { return false; }
                    value = 0;
                }
            }
        } else {
            return false;
        }
        value += addend;
        if (value >= 1ULL << 39 || !store(context, plan->bias + target, value)) { return false; }
    }
    return true;
}
bool app_elf_relocate(
    const unsigned char *image, const struct app_image_plan *plan, const struct app_elf_dynamic *d,
    app_elf_resolve resolve, app_elf_store store, void *context)
{
    return relocate_table(image, plan, d, d->rela, d->rela_bytes, resolve, store, context) &&
        relocate_table(image, plan, d, d->plt, d->plt_bytes, resolve, store, context);
}
const char *app_elf_error(enum app_elf_result r)
{
    static const char *const text[] = {
        "ok",
        "invalid ELF argument",
        "unsupported ELF header",
        "ELF file bounds",
        "invalid ELF load segment",
        "invalid ELF entry",
        "unsupported ELF program header"};
    return (unsigned)r < sizeof(text) / sizeof(text[0]) ? text[r] : "unknown ELF error";
}
