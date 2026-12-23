
#include "native_object.h"

enum { S_PROG = 1, S_SYMS = 2, S_STR = 3, S_RELA = 4, S_BSS = 8 };

uint64_t obj_get(const unsigned char *p, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) { value |= (uint64_t)p[i] << (i * 8); }
    return value;
}
static size_t align_to(size_t n, size_t align) { return (n + align - 1) & ~(align - 1); }

static unsigned obj_machine(void)
{
#if defined(__x86_64__)
    return 62u;
#elif defined(__riscv) && __riscv_xlen == 64
    return 243u;
#else
    return 183u;
#endif
}

static void section(
    unsigned char *p, unsigned name, unsigned type, uint64_t flags, size_t at, size_t bytes, unsigned link,
    unsigned info, unsigned align, unsigned entry)
{
    dev_le(p, name, 4);
    dev_le(p + 4, type, 4);
    dev_le(p + 8, flags, 8);
    dev_le(p + 24, at, 8);
    dev_le(p + 32, bytes, 8);
    dev_le(p + 40, link, 4);
    dev_le(p + 44, info, 4);
    dev_le(p + 48, align, 8);
    dev_le(p + 56, entry, 8);
}

bool native_object(const struct native_image *image, const struct obj_output *out, const char *path)
{
    enum { SHSTR = 5, STRTAB = 6, SYMTAB = 7, RELA = 8, SECTIONS = 11 };
    static const char names[] =
        "\0.text\0.rodata\0.data\0.bss\0.shstrtab\0.strtab\0.symtab\0.rela.text\0.rela.rodata\0.rela.data";
    static const unsigned name_at[] = {0, 1, 7, 15, 21, 26, 36, 44, 52, 63, 76};
    static unsigned char object[OBJ_MAX];
    unsigned char indices[OBJ_SYMBOLS][2];
    unsigned counts[3] = {0};
    for (unsigned i = 0; i < out->relocs; ++i) {
        if (out->reloc[i].section >= NATIVE_BSS || out->reloc[i].symbol >= out->symbols) { return false; }
        ++counts[out->reloc[i].section];
    }
    memset(object, 0, sizeof(object));
    size_t at = 64 + SECTIONS * 64;
    unsigned char *sh = object + 64;
    for (unsigned i = 0; i < NATIVE_SECTIONS; ++i) {
        size_t align = out->align[i] ? out->align[i] : i == NATIVE_TEXT ? 4 : 1;
        at = align_to(at, align);
        size_t bytes = image->size[i];
        section(
            sh + (i + 1) * 64, name_at[i + 1], i == NATIVE_BSS ? S_BSS : S_PROG,
            i == NATIVE_TEXT     ? 6
                : i == NATIVE_RO ? 2
                                 : 3,
            at, bytes, 0, 0, (unsigned)align, 0);
        if (i == NATIVE_BSS) { continue; }
        if (at > sizeof(object) || bytes > sizeof(object) - at) { return false; }
        memcpy(object + at, image->data[i], bytes);
        at += bytes;
    }
    size_t string_bytes = 1;
    for (unsigned i = 0; i < out->symbols; ++i) { string_bytes += strlen(out->symbol[i].name) + 1; }
    if (at > sizeof(object) || sizeof(names) + string_bytes > sizeof(object) - at) { return false; }
    section(sh + SHSTR * 64, name_at[SHSTR], S_STR, 0, at, sizeof(names), 0, 0, 1, 0);
    memcpy(object + at, names, sizeof(names));
    at += sizeof(names);
    size_t strings = at, fill = 1;
    section(sh + STRTAB * 64, name_at[STRTAB], S_STR, 0, at, string_bytes, 0, 0, 1, 0);
    at += string_bytes;
    at = align_to(at, 8);
    size_t syms = at, symbytes = (out->symbols + 1) * 24;
    if (at > sizeof(object) || symbytes > sizeof(object) - at) { return false; }
    unsigned index = 1, first_global = 1;
    for (unsigned global = 0; global < 2; ++global) {
        for (unsigned i = 0; i < out->symbols; ++i) {
            const struct obj_symbol *s = &out->symbol[i];
            if (s->global != (global != 0)) { continue; }
            unsigned char *record = object + syms + index * 24;
            dev_le(indices[i], index++, 2);
            dev_le(record, fill, 4);
            record[4] = (unsigned char)(global << 4);
            dev_le(record + 6, s->section == OBJ_UNDEF ? 0 : s->section == OBJ_ABS ? 0xfff1 : s->section + 1, 2);
            dev_le(record + 8, s->value, 8);
            size_t length = strlen(s->name) + 1;
            memcpy(object + strings + fill, s->name, length);
            fill += length;
        }
        if (!global) { first_global = index; }
    }
    section(sh + SYMTAB * 64, name_at[SYMTAB], S_SYMS, 0, syms, symbytes, STRTAB, first_global, 8, 24);
    at += symbytes;
    for (unsigned i = 0; i < 3; ++i) {
        size_t bytes = counts[i] * 24;
        if (bytes > sizeof(object) - at) { return false; }
        section(sh + (RELA + i) * 64, name_at[RELA + i], S_RELA, 0, at, bytes, SYMTAB, i + 1, 8, 24);
        for (unsigned j = 0; j < out->relocs; ++j) {
            const struct obj_reloc *r = &out->reloc[j];
            if (r->section != i) { continue; }
            dev_le(object + at, r->offset, 8);
            dev_le(object + at + 8, (obj_get(indices[r->symbol], 2) << 32) | r->type, 8);
            dev_le(object + at + 16, (uint64_t)r->addend, 8);
            at += 24;
        }
    }
    memcpy(object, "\177ELF\2\1\1", 7);
    dev_le(object + 16, 1, 2);
    dev_le(object + 18, obj_machine(), 2);
    dev_le(object + 20, 1, 4);
    dev_le(object + 40, 64, 8);
    dev_le(object + 52, 64, 2);
    dev_le(object + 58, 64, 2);
    dev_le(object + 60, SECTIONS, 2);
    dev_le(object + 62, SHSTR, 2);
    return uos_replace(path, object, at) == (int64_t)at;
}

static bool inside(const struct obj_view *o, uint64_t at, uint64_t bytes)
{ return at <= o->bytes && bytes <= o->bytes - at; }

struct obj_section obj_section(const struct obj_view *o, unsigned i)
{
    const unsigned char *p = o->data + o->shoff + i * 64;
    uint64_t entsize = obj_get(p + 56, 8);
    return (struct obj_section){obj_get(p + 24, 8),           obj_get(p + 32, 8),
                                obj_get(p + 48, 8),           obj_get(p + 8, 8),
                                (uint32_t)obj_get(p + 4, 4),  (uint32_t)obj_get(p + 40, 4),
                                (uint32_t)obj_get(p + 44, 4), entsize > UINT32_MAX ? UINT32_MAX : (uint32_t)entsize};
}

int obj_kind(struct obj_section s)
{
    if (!(s.flags & 2)) { return -1; }
    if ((s.flags & ~UINT64_C(7)) || (s.flags & 5) == 5) { return -2; }
    if (s.type == S_BSS && (s.flags & 7) == 3) { return NATIVE_BSS; }
    if (s.type != S_PROG) { return -2; }
    return s.flags & 4 ? NATIVE_TEXT : s.flags & 1 ? NATIVE_DATA : NATIVE_RO;
}

bool obj_symbol(const struct obj_view *o, unsigned i, struct obj_symbol *out)
{
    if (i >= o->symbols) { return false; }
    struct obj_section symbols = obj_section(o, o->symtab), strings = obj_section(o, o->strtab);
    const unsigned char *p = o->data + symbols.offset + i * 24;
    uint64_t at = obj_get(p, 4), value = obj_get(p + 8, 8), bytes = obj_get(p + 16, 8);
    unsigned sec = (unsigned)obj_get(p + 6, 2), binding = p[4] >> 4, type = p[4] & 15;
    if (at >= strings.size || binding > 1 || type > 4 || p[5] > 3) { return false; }
    const char *name = (const char *)o->data + strings.offset + at;
    size_t max = strings.size - at, n = strnlen(name, max < OBJ_NAME ? max : OBJ_NAME);
    if (n == max || n >= OBJ_NAME || (binding && !n)) { return false; }
    if (sec && sec != 0xfff1) {
        if (sec >= o->sections) { return false; }
        struct obj_section s = obj_section(o, sec);
        if (value > s.size || bytes > s.size - value) { return false; }
    }
    *out = (struct obj_symbol){
        .value = value,
        .section = (uint16_t)(!sec                ? OBJ_UNDEF
                                  : sec == 0xfff1 ? OBJ_ABS
                                                  : sec),
        .global = binding != 0};
    memcpy(out->name, name, n + 1);
    return true;
}

bool obj_open(struct obj_view *o, const void *blob, size_t bytes)
{
    const unsigned char *p = blob;
    if (bytes < 64 || memcmp(p, "\177ELF\2\1\1", 7) || obj_get(p + 16, 2) != 1 || obj_get(p + 18, 2) != obj_machine() ||
        obj_get(p + 20, 4) != 1 || obj_get(p + 52, 2) != 64 || obj_get(p + 58, 2) != 64 || obj_get(p + 56, 2)) {
        return false;
    }
    *o = (struct obj_view){
        .data = p, .bytes = bytes, .shoff = obj_get(p + 40, 8), .sections = (unsigned)obj_get(p + 60, 2)};
    if (!o->sections || o->sections > 64 || !inside(o, o->shoff, o->sections * 64u)) { return false; }
    for (unsigned i = 1; i < o->sections; ++i) {
        struct obj_section s = obj_section(o, i);
        if ((s.type != S_BSS && !inside(o, s.offset, s.size)) || obj_kind(s) == -2 ||
            (s.align && ((s.align & (s.align - 1)) || s.align > 4096))) {
            return false;
        }
        if (s.type == S_SYMS) {
            if (o->symtab || !s.link || s.link >= o->sections || s.entsize != 24 || s.size % 24 || !s.size ||
                s.size / 24 > OBJ_SYMBOLS) {
                return false;
            }
            o->symtab = i;
            o->strtab = s.link;
            o->symbols = (unsigned)(s.size / 24);
        }
    }
    if (!o->symtab || obj_section(o, o->strtab).type != S_STR) { return false; }
    for (unsigned i = 0; i < o->symbols; ++i) {
        struct obj_symbol symbol;
        if (!obj_symbol(o, i, &symbol)) { return false; }
    }
    for (unsigned i = 1; i < o->sections; ++i) {
        struct obj_section s = obj_section(o, i);
        if (s.type == 9) { return false; }
        if (s.type == S_RELA &&
            (s.info >= o->sections || !s.info || s.link != o->symtab || s.entsize != 24 || s.size % 24 ||
             s.size / 24 > OBJ_RELOCS)) {
            return false;
        }
    }
    return true;
}

bool obj_patch(unsigned char *data, unsigned type, uint64_t symbol, int64_t addend, uint64_t pc)
{
    uint64_t address;
    if (addend >= 0) {
        if ((uint64_t)addend > UINT64_MAX - symbol) { return false; }
        address = symbol + (uint64_t)addend;
    } else {
        uint64_t delta = 0 - (uint64_t)addend;
        if (delta > symbol) { return false; }
        address = symbol - delta;
    }
    if (type == OBJ_ABS64) {
        dev_le(data, address, 8);
        return true;
    }
    if (address > INT64_MAX || pc > INT64_MAX) { return false; }
    int64_t delta = (int64_t)address - (int64_t)pc;
    uint32_t insn = (uint32_t)obj_get(data, 4), field;
    switch (type) {
        case OBJ_PREL32:
            if (delta < INT32_MIN || delta > INT32_MAX) { return false; }
            insn = (uint32_t)delta;
            break;
        case OBJ_CALL:
        case OBJ_JUMP:
            if (!native_relative(delta, 26, 2, &field) || (insn >> 26) != (type == OBJ_CALL ? 37u : 5u)) {
                return false;
            }
            insn = (insn & 0xfc000000u) | field;
            break;
        case OBJ_ADRP:
        case OBJ_ADR:
            if (type == OBJ_ADRP) { delta = (int64_t)(address & ~4095ULL) - (int64_t)(pc & ~4095ULL); }
            if ((insn & 0x9f000000u) != (type == OBJ_ADRP ? 0x90000000u : 0x10000000u) ||
                !native_relative(delta, 21, type == OBJ_ADRP ? 12 : 0, &field)) {
                return false;
            }
            insn = (insn & 0x9f00001fu) | ((field & 3) << 29) | ((field >> 2) << 5);
            break;
        case OBJ_CONDBR:
            if (!native_relative(delta, 19, 2, &field) ||
                ((insn & 0xff000010u) != 0x54000000u && (insn & 0x7e000000u) != 0x34000000u)) {
                return false;
            }
            insn = (insn & ~0x00ffffe0u) | (field << 5);
            break;
        case OBJ_ADD_LO12:
            if ((insn & 0x7fc00000u) != 0x11000000u) { return false; }
            insn = (insn & ~0x003ffc00u) | ((uint32_t)(address & 4095) << 10);
            break;
        case OBJ_LDST8:
        case OBJ_LDST16:
        case OBJ_LDST32:
        case OBJ_LDST64:
        case OBJ_LDST128: {
            unsigned shift = type == OBJ_LDST8 ? 0 : type == OBJ_LDST128 ? 4 : type - OBJ_LDST16 + 1;
            if ((insn & 0x3b000000u) != 0x39000000u || (address & ((1u << shift) - 1))) { return false; }
            insn = (insn & ~0x003ffc00u) | ((uint32_t)(address & 4095) >> shift << 10);
            break;
        }
        default: return false;
    }
    dev_le(data, insn, 4);
    return true;
}

bool ar_next(
    const unsigned char *archive, size_t bytes, size_t *offset, char member[17], const unsigned char **data,
    size_t *size)
{
    size_t at = *offset;
    if (at > bytes || bytes - at < 60 || archive[at + 58] != '`' || archive[at + 59] != '\n') { return false; }
    unsigned n = 0;
    const unsigned char *p = archive + at;
    while (n < 16 && p[n] != ' ') {
        member[n] = (char)p[n];
        ++n;
    }
    member[n] = 0;
    if (!n) { return false; }
    size_t size_value = 0;
    unsigned i = 48;
    for (; i < 58 && p[i] >= '0' && p[i] <= '9'; ++i) {
        unsigned digit = p[i] - '0';
        if (size_value > (SIZE_MAX - digit) / 10) { return false; }
        size_value = size_value * 10 + digit;
    }
    if (i == 48) { return false; }
    for (; i < 58; ++i) {
        if (p[i] != ' ') { return false; }
    }
    at += 60;
    if (size_value > bytes - at || (size_value & 1 && (size_value == bytes - at || archive[at + size_value] != '\n'))) {
        return false;
    }
    *data = archive + at;
    *size = size_value;
    *offset = at + size_value + (size_value & 1);
    return true;
}

void ar_header(unsigned char *p, const char *name, size_t size)
{
    memset(p, ' ', 60);
    size_t len = strlen(name);
    memcpy(p, name, len);
    if (name[0] != '/') { p[len] = '/'; }
    p[16] = p[28] = p[34] = '0';
    memcpy(p + 40, "100644", 6);
    char decimal[12];
    int bytes = snprintf(decimal, sizeof(decimal), "%u", (unsigned)size);
    memcpy(p + 48, decimal, (size_t)bytes);
    p[58] = '`';
    p[59] = '\n';
}
