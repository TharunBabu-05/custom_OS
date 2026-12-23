#include "native_object.h"

enum { LABEL_MAX = 256, LABEL_BYTES = 40 };
struct label {
    char name[LABEL_BYTES];
    unsigned section;
    size_t offset;
};
struct assembler {
    struct native_image image;
    struct obj_output object;
    uint16_t lines[NATIVE_SECTION_MAX / 4];
    bool relocatable;
    struct label labels[LABEL_MAX];
    size_t count, data_size;
    unsigned pass, section, line;
    const char *p;
    char entry[LABEL_BYTES];
};
struct reg {
    unsigned n;
    bool wide, sp;
};

static void space(struct assembler *a)
{
    while (*a->p == ' ' || *a->p == '\t' || *a->p == '\r') { ++a->p; }
}

static bool take(struct assembler *a, char c)
{
    space(a);
    if (*a->p != c) { return false; }
    ++a->p;
    return true;
}

static bool word(struct assembler *a, char name[LABEL_BYTES])
{
    space(a);
    if (!isalpha(*a->p) && *a->p != '_' && *a->p != '.') { return false; }
    size_t n = 0;
    while (isalnum(*a->p) || *a->p == '_' || *a->p == '.') {
        if (n + 1 == LABEL_BYTES) { return false; }
        name[n++] = *a->p++;
    }
    name[n] = 0;
    return true;
}

static const struct label *lookup(const struct assembler *a, const char *name)
{
    for (size_t i = 0; i < a->count; ++i) {
        if (!strcmp(a->labels[i].name, name)) { return &a->labels[i]; }
    }
    return NULL;
}

static int symbol(struct assembler *a, const char *name)
{
    for (unsigned i = 0; i < a->object.symbols; ++i) {
        if (!strcmp(a->object.symbol[i].name, name)) { return (int)i; }
    }
    if (a->object.symbols == OBJ_SYMBOLS) { return -1; }
    unsigned i = a->object.symbols++;
    (void)strlcpy(a->object.symbol[i].name, name, sizeof(a->object.symbol[i].name));
    a->object.symbol[i].section = OBJ_UNDEF;
    return (int)i;
}

static bool relocate(struct assembler *a, const char *name, unsigned type)
{
    if (a->pass == 1) { return true; }
    int index = symbol(a, name);
    if (index < 0 || a->object.relocs == OBJ_RELOCS) { return false; }
    struct obj_symbol *s = &a->object.symbol[index];
    if (s->section == OBJ_UNDEF && !s->global) { return false; }
    a->object.reloc[a->object.relocs++] =
        (struct obj_reloc){(uint32_t)a->image.size[NATIVE_TEXT], (uint16_t)index, (uint16_t)type, NATIVE_TEXT, 0};
    return true;
}

static bool number(struct assembler *a, uint64_t *value)
{
    space(a);
    (void)take(a, '#');
    bool negative = take(a, '-');
    unsigned base = 10;
    if (a->p[0] == '0' && (a->p[1] == 'x' || a->p[1] == 'X')) {
        a->p += 2;
        base = 16;
    }
    const char *start = a->p;
    uint64_t n = 0;
    while (isxdigit(*a->p)) {
        unsigned digit = isdigit(*a->p) ? (unsigned)(*a->p - '0') : (unsigned)(tolower(*a->p) - 'a' + 10);
        if (digit >= base) { break; }
        if (n > (UINT64_MAX - digit) / base) { return false; }
        n = n * base + digit;
        ++a->p;
    }
    if (a->p == start) { return false; }
    *value = negative ? 0 - n : n;
    return true;
}

static bool read_reg(struct assembler *a, struct reg *r)
{
    char name[LABEL_BYTES];
    if (!word(a, name)) { return false; }
    if (!strcmp(name, "sp") || !strcmp(name, "wsp")) {
        *r = (struct reg){31, name[0] == 's', true};
        return true;
    }
    if (name[0] != 'x' && name[0] != 'w') { return false; }
    unsigned n = 31;
    if (strcmp(name + 1, "zr") && !app_args_uint(name + 1, 30, &n)) { return false; }
    *r = (struct reg){n, name[0] == 'x', false};
    return true;
}

static bool quoted(struct assembler *a, bool zero)
{
    if (!take(a, '"')) { return false; }
    while (*a->p && *a->p != '"') {
        unsigned char ch = (unsigned char)*a->p++;
        if (ch == '\\') {
            ch = (unsigned char)*a->p;
            if (!ch) { return false; }
            ++a->p;
            if (ch == 'n') {
                ch = '\n';
            } else if (ch == 'r') {
                ch = '\r';
            } else if (ch == 't') {
                ch = '\t';
            } else if (ch == '0') {
                ch = 0;
            } else if (ch != '"' && ch != '\\') {
                return false;
            }
        }
        if (!native_emit(&a->image, a->section, &ch, 1)) { return false; }
    }
    if (*a->p != '"') { return false; }
    ++a->p;
    return !zero || native_emit(&a->image, a->section, NULL, 1);
}

static bool directive(struct assembler *a, const char *op)
{
    static const char *const sections[] = {".text", ".rodata", ".data", ".bss"};
    char name[LABEL_BYTES];
    bool section = !strcmp(op, ".section");
    if (section) {
        if (!word(a, name)) { return false; }
        op = name;
    }
    for (unsigned i = 0; i < NATIVE_SECTIONS; ++i) {
        if (!strcmp(op, sections[i])) {
            a->section = i;
            return true;
        }
    }
    if (section) { return false; }
    if (!strcmp(op, ".global") || !strcmp(op, ".globl") || !strcmp(op, ".entry") || !strcmp(op, ".extern")) {
        char name[LABEL_BYTES];
        if (!word(a, name)) { return false; }
        if (!strcmp(op, ".entry")) {
            (void)strlcpy(a->entry, name, sizeof(a->entry));
        } else if (a->relocatable && a->pass == 1) {
            int i = symbol(a, name);
            if (i < 0) { return false; }
            a->object.symbol[i].global = true;
        }
        return true;
    }
    if (!strcmp(op, ".ascii") || !strcmp(op, ".asciz")) { return quoted(a, !strcmp(op, ".asciz")); }
    uint64_t value;
    if (!number(a, &value)) { return false; }
    if (!strcmp(op, ".zero") || !strcmp(op, ".space")) {
        return value <= NATIVE_SECTION_MAX && native_emit(&a->image, a->section, NULL, (size_t)value);
    }
    if (!strcmp(op, ".balign") || !strcmp(op, ".p2align")) {
        if (!strcmp(op, ".p2align")) {
            if (value > 12) { return false; }
            value = UINT64_C(1) << value;
        }
        if (!value || value > 4096 || (value & (value - 1))) { return false; }
        size_t at = a->image.size[a->section];
        if (a->relocatable) {
            if (a->object.align[a->section] < value) { a->object.align[a->section] = (unsigned)value; }
        } else if (a->section == NATIVE_TEXT) {
            at += NATIVE_HEADER;
        }
        return native_emit(&a->image, a->section, NULL, (size_t)((0 - at) & (value - 1)));
    }
    unsigned width = !strcmp(op, ".byte") ? 1
        : !strcmp(op, ".hword")           ? 2
        : !strcmp(op, ".word")            ? 4
        : !strcmp(op, ".quad")            ? 8
                                          : 0;
    if (!width) { return false; }
    for (;;) {
        unsigned char encoded[8];
        uint64_t mask = width == 8 ? UINT64_MAX : (UINT64_C(1) << (width * 8)) - 1;
        if (value > mask && value < UINT64_MAX - (mask >> 1)) { return false; }
        dev_le(encoded, value, width);
        if (!native_emit(&a->image, a->section, encoded, width)) { return false; }
        if (!take(a, ',')) { return true; }
        if (!number(a, &value)) { return false; }
    }
}

static bool target(struct assembler *a, unsigned bits, unsigned shift, unsigned type, uint32_t *field)
{
    char name[LABEL_BYTES];
    if (!word(a, name)) { return false; }
    *field = 0;
    if (a->relocatable) { return relocate(a, name, type); }
    if (a->pass == 1) { return true; }
    const struct label *label = lookup(a, name);
    if (!label || (shift && label->section != NATIVE_TEXT)) { return false; }
    struct native_image *image = &a->image;
    size_t saved = image->size[NATIVE_DATA];
    image->size[NATIVE_DATA] = a->data_size;
    uint64_t dest = native_address(image, label->section, label->offset);
    image->size[NATIVE_DATA] = saved;
    uint64_t here = native_address(&a->image, NATIVE_TEXT, a->image.size[NATIVE_TEXT]);
    return native_relative((int64_t)dest - (int64_t)here, bits, shift, field);
}

static bool arithmetic(struct assembler *a, const char *op, struct reg d, uint32_t *code)
{
    bool cmp = !strcmp(op, "cmp"), sub = cmp || !strcmp(op, "sub") || !strcmp(op, "subs");
    bool flags = cmp || !strcmp(op, "adds") || !strcmp(op, "subs");
    struct reg n = d, m;
    uint64_t value;
    if (cmp) {
        d.n = 31;
        d.sp = false;
    } else if (!read_reg(a, &n) || n.wide != d.wide || !take(a, ',')) {
        return false;
    }
    uint32_t common = (d.wide ? 0x80000000U : 0) | (sub ? 0x40000000U : 0) | (flags ? 0x20000000U : 0) | n.n << 5 | d.n;
    const char *saved = a->p;
    if (!sub && !flags && d.wide && a->relocatable && take(a, ':')) {
        char modifier[LABEL_BYTES], name[LABEL_BYTES];
        if (!word(a, modifier) || strcmp(modifier, "lo12") || !take(a, ':') || !word(a, name) ||
            !relocate(a, name, OBJ_ADD_LO12)) {
            return false;
        }
        *code = 0x11000000U | common;
        return true;
    }
    if (number(a, &value)) {
        if (value > 4095 || (n.n == 31 && !n.sp) || (d.n == 31 && d.sp == flags)) { return false; }
        *code = 0x11000000U | common | (uint32_t)value << 10;
        return true;
    }
    a->p = saved;
    if (!read_reg(a, &m) || d.sp || n.sp || m.sp || m.wide != d.wide) { return false; }
    *code = 0x0b000000U | common | m.n << 16;
    return true;
}

static bool load_store(struct assembler *a, const char *op, struct reg d, uint32_t *code)
{
    struct reg base;
    uint64_t offset = 0;
    bool byte = !strcmp(op, "ldrb") || !strcmp(op, "strb");
    unsigned unit = byte ? 1 : d.wide ? 8 : 4;
    if (d.sp || (byte && d.wide) || !take(a, '[') || !read_reg(a, &base) || !base.wide || (base.n == 31 && !base.sp)) {
        return false;
    }
    if (take(a, ',') && !number(a, &offset)) { return false; }
    if (!take(a, ']') || offset % unit || offset / unit > 4095) { return false; }
    *code = (byte         ? 0x39000000U
                 : d.wide ? 0xf9000000U
                          : 0xb9000000U) |
        (op[0] == 'l' ? 0x00400000U : 0) | (uint32_t)(offset / unit) << 10 | base.n << 5 | d.n;
    return true;
}

static bool instruction(struct assembler *a, const char *op)
{
    static const char *const conditions[] = {"eq", "ne", "cs", "cc", "mi", "pl", "vs",
                                             "vc", "hi", "ls", "ge", "lt", "gt", "le"};
    if (a->section != NATIVE_TEXT) { return false; }
    uint32_t code = 0, field = 0;
    uint64_t value;
    struct reg d, m;
    if (!strcmp(op, "nop")) {
        code = 0xd503201fU;
    } else if (!strcmp(op, "ret") || !strcmp(op, "br") || !strcmp(op, "blr")) {
        space(a);
        d = (struct reg){30, true, false};
        if (strcmp(op, "ret") || (*a->p && strncmp(a->p, "//", 2))) {
            if (!read_reg(a, &d) || !d.wide || d.n == 31) { return false; }
        }
        code = (!strcmp(op, "ret") ? 0xd65f0000U : !strcmp(op, "br") ? 0xd61f0000U : 0xd63f0000U) | d.n << 5;
    } else if (!strcmp(op, "svc") || !strcmp(op, "brk")) {
        if (!number(a, &value) || value > 65535) { return false; }
        code = (!strcmp(op, "brk") ? 0xd4200000U : 0xd4000001U) | (uint32_t)value << 5;
    } else if (!strcmp(op, "b") || !strcmp(op, "bl")) {
        if (!target(a, 26, 2, !strcmp(op, "bl") ? OBJ_CALL : OBJ_JUMP, &field)) { return false; }
        code = (!strcmp(op, "b") ? 0x14000000U : 0x94000000U) | field;
    } else if (!strncmp(op, "b.", 2)) {
        unsigned cc = 0;
        while (cc < sizeof(conditions) / sizeof(*conditions) && strcmp(op + 2, conditions[cc])) { ++cc; }
        if (cc == sizeof(conditions) / sizeof(*conditions) || !target(a, 19, 2, OBJ_CONDBR, &field)) { return false; }
        code = 0x54000000U | field << 5 | cc;
    } else {
        if (!read_reg(a, &d) || !take(a, ',')) { return false; }
        uint32_t sf = d.wide ? 0x80000000U : 0;
        if (!strcmp(op, "mov")) {
            const char *saved = a->p;
            if (number(a, &value)) {
                if (d.sp || (!d.wide && value > UINT32_MAX && value < UINT64_C(0xffffffff80000000))) { return false; }
                return native_mov(&a->image, d.n, d.wide, value);
            }
            a->p = saved;
            if (!read_reg(a, &m) || d.wide != m.wide) { return false; }
            if (d.sp || m.sp) {
                if ((d.n == 31 && !d.sp) || (m.n == 31 && !m.sp)) { return false; }
                code = 0x11000000U | sf | m.n << 5 | d.n;
            } else {
                code = 0x2a0003e0U | sf | m.n << 16 | d.n;
            }
        } else if (!strcmp(op, "adr")) {
            if (!d.wide || d.sp || !target(a, 21, 0, OBJ_ADR, &field)) { return false; }
            code = 0x10000000U | (field & 3U) << 29 | (field >> 2) << 5 | d.n;
        } else if (!strcmp(op, "adrp")) {
            char name[LABEL_BYTES];
            if (!a->relocatable || !d.wide || d.sp || !word(a, name) || !relocate(a, name, OBJ_ADRP)) { return false; }
            code = 0x90000000U | d.n;
        } else if (!strcmp(op, "cbz") || !strcmp(op, "cbnz")) {
            if (d.sp || !target(a, 19, 2, OBJ_CONDBR, &field)) { return false; }
            code = 0x34000000U | sf | (!strcmp(op, "cbnz") ? 0x01000000U : 0) | field << 5 | d.n;
        } else if (!strcmp(op, "add") || !strcmp(op, "adds") || !strcmp(op, "sub") || !strcmp(op, "subs") ||
                   !strcmp(op, "cmp")) {
            if (!arithmetic(a, op, d, &code)) { return false; }
        } else if (!strcmp(op, "ldr") || !strcmp(op, "str") || !strcmp(op, "ldrb") || !strcmp(op, "strb")) {
            if (!load_store(a, op, d, &code)) { return false; }
        } else {
            return false;
        }
    }
    return native_insn(&a->image, code);
}

static bool assemble_line(struct assembler *a)
{
    char name[LABEL_BYTES];
    space(a);
    while (*a->p && strncmp(a->p, "//", 2)) {
        if (!word(a, name)) { return false; }
        if (!take(a, ':')) {
            if (!(name[0] == '.' ? directive(a, name) : instruction(a, name))) { return false; }
            space(a);
            return !*a->p || !strncmp(a->p, "//", 2);
        }
        if (a->pass == 1) {
            if (a->count == LABEL_MAX || lookup(a, name)) { return false; }
            struct label *label = &a->labels[a->count++];
            (void)strlcpy(label->name, name, sizeof(label->name));
            label->section = a->section;
            label->offset = a->image.size[a->section];
            if (a->relocatable) {
                int i = symbol(a, name);
                if (i < 0) { return false; }
                struct obj_symbol *s = &a->object.symbol[i];
                s->section = (uint16_t)label->section;
                s->value = label->offset;
            }
        }
        space(a);
    }
    return true;
}

static bool assemble(struct assembler *a, char *source)
{
    for (a->pass = 1; a->pass <= 2; ++a->pass) {
        a->section = NATIVE_TEXT;
        a->line = 1;
        memset(a->image.size, 0, sizeof(a->image.size));
        char *line = source;
        while (*line) {
            char *next = strchr(line, '\n');
            if (next) { *next = 0; }
            a->p = line;
            size_t first = a->image.size[NATIVE_TEXT];
            bool ok = assemble_line(a);
            if (a->pass == 2) {
                for (size_t i = first / 4; i < a->image.size[NATIVE_TEXT] / 4; ++i) { a->lines[i] = (uint16_t)a->line; }
            }
            if (next) { *next = '\n'; }
            if (!ok) { return false; }
            if (!next) { break; }
            line = next + 1;
            ++a->line;
        }
        a->data_size = a->image.size[NATIVE_DATA];
    }
    return true;
}

int app_main(void)
{
    char input[DEV_PATH], output[DEV_PATH], option[8], map[DEV_PATH] = {0};
    bool object = uos_argc() == 5 && uos_arg(1, option, sizeof(option)) == 2 && !strcmp(option, "-c");
    bool debug = uos_argc() == 6 && uos_arg(1, option, sizeof(option)) == 2 && !strcmp(option, "-g") &&
        uos_arg(2, map, sizeof(map)) > 0 && dev_data_path(map);
    unsigned first = object ? 2 : debug ? 3 : 1;
    if (uos_argc() != first + 3 || uos_arg(first, input, sizeof(input)) <= 0 ||
        uos_arg(first + 1, output, sizeof(output)) <= 0 || strcmp(output, "-o") ||
        uos_arg(first + 2, output, sizeof(output)) <= 0 || !dev_data_path(output) ||
        (debug && (!strcmp(map, output) || !strcmp(map, input)))) {
        uos_puts("Usage: uasm [-c | -g /data/MAP] SOURCE -o /data/OUTPUT\n");
        return 2;
    }
    size_t bytes;
    char *source = dev_source(input, DEV_SOURCE_MAX, &bytes);
    static struct assembler workspace;
    struct assembler *a = &workspace;
    if (!source) {
        uos_puts("uasm: cannot read source\n");
        return 1;
    }
    (void)strlcpy(a->entry, "_start", sizeof(a->entry));
    a->relocatable = object;
    bool ok = assemble(a, source);
    const struct label *entry = lookup(a, a->entry);
    if (!ok) {
        printf("uasm: invalid statement or reference on line %u\n", a->line);
    } else if (object) {
        ok = native_object(&a->image, &a->object, output);
    } else if (!entry || entry->section != NATIVE_TEXT) {
        uos_puts("uasm: missing text entry label\n");
        ok = false;
    } else if (!native_elf(&a->image, entry->offset, output)) {
        uos_puts("uasm: cannot publish ELF\n");
        ok = false;
    } else if (debug && !native_debug_map(&a->image, a->lines, map)) {
        uos_puts("uasm: cannot publish line map\n");
        ok = false;
    }
    free(source);
    return ok ? 0 : 1;
}
