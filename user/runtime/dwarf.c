/* DWARF reader for udbg (task 605); see dwarf.h. Self-contained (no libc
 * string calls) so the same file builds for user programs and host tests. */
#include "dwarf.h"

struct cursor {
    const unsigned char *p, *end;
    bool bad;
};

static struct cursor cursor_of(const struct dwarf_section *s, uint64_t offset)
{
    if (!s->data || offset > s->size) { return (struct cursor){0, 0, true}; }
    return (struct cursor){s->data + offset, s->data + s->size, false};
}
static bool left(const struct cursor *c, uint64_t n) { return !c->bad && n <= (uint64_t)(c->end - c->p); }
static uint64_t take(struct cursor *c, unsigned n)
{
    if (!left(c, n)) {
        c->bad = true;
        return 0;
    }
    uint64_t value = 0;
    for (unsigned i = 0; i < n; ++i) { value |= (uint64_t)c->p[i] << (8 * i); }
    c->p += n;
    return value;
}
static void skip(struct cursor *c, uint64_t n)
{
    if (!left(c, n)) {
        c->bad = true;
        return;
    }
    c->p += n;
}
static uint64_t uleb(struct cursor *c)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        uint64_t byte = take(c, 1);
        if (c->bad) { return 0; }
        value |= (byte & 127) << shift;
        if (!(byte & 128)) { return value; }
    }
    c->bad = true;
    return 0;
}
static int64_t sleb(struct cursor *c)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        uint64_t byte = take(c, 1);
        if (c->bad) { return 0; }
        value |= (byte & 127) << shift;
        if (!(byte & 128)) {
            if ((byte & 64) && shift + 7 < 64) { value |= UINT64_MAX << (shift + 7); }
            return (int64_t)value;
        }
    }
    c->bad = true;
    return 0;
}
static const char *cstr(struct cursor *c)
{
    const unsigned char *s = c->p;
    while (!c->bad && c->p < c->end && *c->p) { ++c->p; }
    if (c->bad || c->p >= c->end) {
        c->bad = true;
        return 0;
    }
    ++c->p;
    return (const char *)s;
}
/* A string at offset in a string section, or NULL. */
static const char *string_at(const struct dwarf_section *s, uint64_t offset)
{
    struct cursor c = cursor_of(s, offset);
    return cstr(&c);
}
static size_t length(const char *s)
{
    size_t n = 0;
    while (s && s[n]) { ++n; }
    return n;
}
static bool same(const char *a, const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool dwarf_open(struct dwarf *d, const void *elf, size_t bytes)
{
    *d = (struct dwarf){.elf = {elf, bytes, 0}};
    struct cursor h = cursor_of(&d->elf, 0);
    if (!left(&h, 64) || h.p[0] != 0x7f || h.p[1] != 'E' || h.p[2] != 'L' || h.p[3] != 'F' || h.p[4] != 2 ||
        h.p[5] != 1) {
        return false;
    }
    struct cursor field = cursor_of(&d->elf, 40);
    uint64_t shoff = take(&field, 8);
    field = cursor_of(&d->elf, 58);
    uint64_t entsize = take(&field, 2), count = take(&field, 2), names = take(&field, 2);
    if (field.bad || entsize != 64 || !count || names >= count || shoff > bytes || count * 64 > bytes - shoff) {
        return false;
    }
    struct cursor table = cursor_of(&d->elf, shoff + names * 64 + 24);
    uint64_t names_offset = take(&table, 8), names_size = take(&table, 8);
    if (table.bad || names_offset > bytes || names_size > bytes - names_offset) { return false; }
    struct dwarf_section strings = {(const unsigned char *)elf + names_offset, (size_t)names_size, 0};
    static const char *const wanted[] = {".debug_info",     ".debug_abbrev", ".debug_line", ".debug_str",
                                         ".debug_line_str", ".debug_frame",  ".symtab",     ".strtab"};
    struct dwarf_section *slots[] = {&d->info,     &d->abbrev, &d->line,   &d->str,
                                     &d->line_str, &d->frame,  &d->symtab, &d->strtab};
    for (uint64_t i = 0; i < count; ++i) {
        struct cursor s = cursor_of(&d->elf, shoff + i * 64);
        uint64_t name = take(&s, 4), type = take(&s, 4);
        (void)take(&s, 8);
        uint64_t address = take(&s, 8), offset = take(&s, 8), size = take(&s, 8);
        const char *text = string_at(&strings, name);
        if (s.bad || !text || type == 8 /* NOBITS */ || offset > bytes || size > bytes - offset) { continue; }
        for (unsigned w = 0; w < sizeof(wanted) / sizeof(*wanted); ++w) {
            if (same(text, wanted[w])) {
                *slots[w] = (struct dwarf_section){(const unsigned char *)elf + offset, (size_t)size, address};
            }
        }
    }
    return d->line.data || d->info.data || d->symtab.data;
}

/* ---- Line tables ---- */

enum { FILES = 64, DIRECTORIES = 32 };
struct line_unit {
    unsigned version, minimum, base, range, opcode_base, default_stmt;
    const unsigned char *lengths;
    const char *directories[DIRECTORIES], *files[FILES];
    unsigned file_directory[FILES], directory_count, file_count;
    struct cursor program;
};
struct line_row {
    uint64_t address;
    unsigned file, line;
    bool stmt, end;
};

/* A v5 entry field: a string by form, or a number by form. */
static bool entry_field(const struct dwarf *d, struct cursor *c, uint64_t form, const char **text, uint64_t *number)
{
    *text = 0;
    *number = 0;
    switch (form) {
        case 0x08: *text = cstr(c); break; /* string */
        case 0x1f: *text = string_at(&d->line_str, take(c, 4)); break; /* line_strp */
        case 0x0e: *text = string_at(&d->str, take(c, 4)); break; /* strp */
        case 0x0f: *number = uleb(c); break; /* udata */
        case 0x0b: *number = take(c, 1); break; /* data1 */
        case 0x05: *number = take(c, 2); break; /* data2 */
        case 0x06: *number = take(c, 4); break; /* data4 */
        case 0x07: *number = take(c, 8); break; /* data8 */
        case 0x1e: skip(c, 16); break; /* data16 (MD5) */
        case 0x09: skip(c, uleb(c)); break; /* block */
        default: return false;
    }
    return !c->bad;
}
static bool v5_entries(const struct dwarf *d, struct cursor *c, struct line_unit *u, bool files)
{
    unsigned formats = (unsigned)take(c, 1);
    uint64_t kinds[8], forms[8];
    if (formats > 8) { return false; }
    for (unsigned i = 0; i < formats; ++i) {
        kinds[i] = uleb(c);
        forms[i] = uleb(c);
    }
    uint64_t count = uleb(c);
    if (c->bad || count > (files ? FILES : DIRECTORIES)) { return false; }
    for (uint64_t n = 0; n < count; ++n) {
        const char *path = 0;
        uint64_t directory = 0;
        for (unsigned i = 0; i < formats; ++i) {
            const char *text;
            uint64_t number;
            if (!entry_field(d, c, forms[i], &text, &number)) { return false; }
            if (kinds[i] == 1) { path = text; } /* DW_LNCT_path */
            if (kinds[i] == 2) { directory = number; } /* DW_LNCT_directory_index */
        }
        if (!path) { return false; }
        if (files) {
            u->files[n] = path;
            u->file_directory[n] = (unsigned)directory;
        } else {
            u->directories[n] = path;
        }
    }
    if (files) {
        u->file_count = (unsigned)count;
    } else {
        u->directory_count = (unsigned)count;
    }
    return true;
}
/* Parse the unit at *c (positioned at its length); advance *c past it. */
static bool line_unit(const struct dwarf *d, struct cursor *c, struct line_unit *u)
{
    uint64_t unit_length = take(c, 4);
    if (c->bad || unit_length >= 0xfffffff0u || !left(c, unit_length)) { return false; }
    struct cursor unit = {c->p, c->p + unit_length, false};
    c->p += unit_length;
    *u = (struct line_unit){.version = (unsigned)take(&unit, 2)};
    if (u->version < 2 || u->version > 5) { return false; }
    if (u->version == 5) {
        unsigned address_size = (unsigned)take(&unit, 1);
        (void)take(&unit, 1);
        if (address_size != 8) { return false; }
    }
    uint64_t header = take(&unit, 4);
    if (!left(&unit, header)) { return false; }
    struct cursor h = {unit.p, unit.p + header, false};
    u->program = (struct cursor){unit.p + header, unit.end, false};
    u->minimum = (unsigned)take(&h, 1);
    if (u->version >= 4) { (void)take(&h, 1); } /* maximum operations per instruction */
    u->default_stmt = (unsigned)take(&h, 1);
    u->base = (unsigned)take(&h, 1);
    u->range = (unsigned)take(&h, 1);
    u->opcode_base = (unsigned)take(&h, 1);
    if (h.bad || !u->minimum || !u->range || !u->opcode_base || !left(&h, u->opcode_base - 1)) { return false; }
    u->lengths = h.p;
    h.p += u->opcode_base - 1;
    if (u->version == 5) { return v5_entries(d, &h, u, false) && v5_entries(d, &h, u, true); }
    /* v2-v4: directory 0 is the compilation directory (unnamed); files from 1. */
    u->directories[0] = 0;
    u->directory_count = 1;
    const char *s;
    while ((s = cstr(&h)) && *s) {
        if (u->directory_count == DIRECTORIES) { return false; }
        u->directories[u->directory_count++] = s;
    }
    u->files[0] = 0;
    u->file_count = 1;
    while ((s = cstr(&h)) && *s) {
        if (u->file_count == FILES) { return false; }
        u->file_directory[u->file_count] = (unsigned)uleb(&h);
        (void)uleb(&h);
        (void)uleb(&h);
        u->files[u->file_count++] = s;
    }
    return !h.bad;
}
/* Run a unit's program; visit returns true to stop. */
static bool
line_rows(struct line_unit *u, bool (*visit)(void *, const struct line_unit *, const struct line_row *), void *context)
{
    struct cursor c = u->program;
    struct line_row row = {0, 1, 1, u->default_stmt != 0, false};
    while (!c.bad && c.p < c.end) {
        unsigned op = (unsigned)take(&c, 1);
        bool emit = false;
        if (op >= u->opcode_base) {
            unsigned adjust = op - u->opcode_base;
            row.address += (uint64_t)(adjust / u->range) * u->minimum;
            row.line += (unsigned)((int)(int8_t)u->base + (int)(adjust % u->range));
            emit = true;
        } else if (op == 0) {
            uint64_t size = uleb(&c);
            if (!left(&c, size) || !size) { return false; }
            struct cursor e = {c.p, c.p + size, false};
            c.p += size;
            unsigned code = (unsigned)take(&e, 1);
            if (code == 1) {
                row.end = true;
                emit = true;
            } else if (code == 2 && size == 9) {
                row.address = take(&e, 8);
            }
        } else {
            switch (op) {
                case 1: emit = true; break; /* copy */
                case 2: row.address += uleb(&c) * u->minimum; break;
                case 3: row.line = (unsigned)((int64_t)row.line + sleb(&c)); break;
                case 4: row.file = (unsigned)uleb(&c); break;
                case 5: (void)uleb(&c); break; /* column */
                case 6: row.stmt = !row.stmt; break;
                case 7: break; /* basic block */
                case 8: row.address += (uint64_t)((255 - u->opcode_base) / u->range) * u->minimum; break;
                case 9: row.address += take(&c, 2); break;
                default:
                    for (unsigned n = 0; n < u->lengths[op - 1]; ++n) { (void)uleb(&c); }
                    break;
            }
        }
        if (!emit || c.bad) { continue; }
        if (visit(context, u, &row)) { return true; }
        if (row.end) { row = (struct line_row){0, 1, 1, u->default_stmt != 0, false}; }
    }
    return false;
}
static bool for_each_unit(
    const struct dwarf *d, bool (*visit)(void *, const struct line_unit *, const struct line_row *), void *context)
{
    struct cursor c = cursor_of(&d->line, 0);
    while (!c.bad && c.p < c.end) {
        struct line_unit u;
        if (!line_unit(d, &c, &u)) { return false; }
        if (line_rows(&u, visit, context)) { return true; }
    }
    return false;
}
static const char *file_name(const struct line_unit *u, unsigned file, const char **directory)
{
    *directory = 0;
    if (file >= u->file_count || !u->files[file]) { return 0; }
    unsigned dir = u->file_directory[file];
    if (dir && dir < u->directory_count) { *directory = u->directories[dir]; }
    return u->files[file];
}

struct find_pc {
    uint64_t pc;
    bool have;
    struct line_row previous;
    const struct line_unit *unit;
    struct dwarf_line *out;
    bool found;
};
static bool visit_pc(void *context, const struct line_unit *u, const struct line_row *row)
{
    struct find_pc *f = context;
    if (f->have && f->unit == u && f->previous.address <= f->pc && f->pc < row->address) {
        const char *directory, *name = file_name(u, f->previous.file, &directory);
        if (name) {
            size_t used = 0;
            if (directory && name[0] != '/') {
                for (size_t i = 0; directory[i] && used + 2 < sizeof(f->out->file); ++i) {
                    f->out->file[used++] = directory[i];
                }
                f->out->file[used++] = '/';
            }
            for (size_t i = 0; name[i] && used + 1 < sizeof(f->out->file); ++i) { f->out->file[used++] = name[i]; }
            f->out->file[used] = 0;
            f->out->line = f->previous.line;
            f->out->start = f->previous.address;
            f->out->end = row->address;
            f->found = true;
            return true;
        }
    }
    f->unit = u;
    f->previous = *row;
    f->have = !row->end;
    return false;
}
bool dwarf_line_at(const struct dwarf *d, uint64_t pc, struct dwarf_line *out)
{
    struct find_pc f = {.pc = pc, .out = out};
    *out = (struct dwarf_line){0};
    (void)for_each_unit(d, visit_pc, &f);
    return f.found;
}

/* Does path end with suffix at a path boundary? */
static bool ends_with(const char *directory, const char *path, const char *suffix)
{
    size_t p = length(path), s = length(suffix);
    if (s <= p) {
        for (size_t i = 0; i < s; ++i) {
            if (path[p - s + i] != suffix[i]) { return false; }
        }
        return s == p || path[p - s - 1] == '/';
    }
    /* The suffix may span the directory and the name. */
    size_t d = length(directory), rest = s - p;
    if (!directory || suffix[rest - 1] != '/' || rest - 1 > d) { return false; }
    for (size_t i = 0; i < p; ++i) {
        if (path[i] != suffix[rest + i]) { return false; }
    }
    for (size_t i = 0; i + 1 < rest; ++i) {
        if (directory[d - (rest - 1) + i] != suffix[i]) { return false; }
    }
    return rest - 1 == d || directory[d - rest] == '/';
}
struct find_line {
    const char *file;
    unsigned line, best_line;
    uint64_t best;
};
static bool visit_line(void *context, const struct line_unit *u, const struct line_row *row)
{
    struct find_line *f = context;
    const char *directory, *name = file_name(u, row->file, &directory);
    if (row->end || !row->stmt || !name || !ends_with(directory, name, f->file) || row->line < f->line) {
        return false;
    }
    if (!f->best || row->line < f->best_line || (row->line == f->best_line && row->address < f->best)) {
        f->best = row->address;
        f->best_line = row->line;
    }
    return false;
}
uint64_t dwarf_line_address(const struct dwarf *d, const char *file, unsigned line, unsigned *actual)
{
    struct find_line f = {file, line, 0, 0};
    (void)for_each_unit(d, visit_line, &f);
    if (actual) { *actual = f.best ? f.best_line : 0; }
    return f.best;
}

struct find_prologue {
    uint64_t low, result;
    unsigned first_line;
    bool started;
};
static bool visit_prologue(void *context, const struct line_unit *u, const struct line_row *row)
{
    (void)u;
    struct find_prologue *f = context;
    if (row->end) {
        f->started = false;
        return false;
    }
    if (!f->started) {
        if (row->address == f->low) {
            f->started = true;
            f->first_line = row->line;
        }
        return false;
    }
    if (row->address > f->low && row->line != f->first_line && row->stmt) {
        f->result = row->address;
        return true;
    }
    return false;
}
uint64_t dwarf_after_prologue(const struct dwarf *d, uint64_t low)
{
    struct find_prologue f = {low, 0, 0, false};
    (void)for_each_unit(d, visit_prologue, &f);
    return f.result ? f.result : low;
}

/* ---- Call-frame information (.debug_frame) ---- */

enum { STATE_DEPTH = 4 };
struct cie {
    uint64_t code_align;
    int64_t data_align;
    unsigned return_register;
    struct cursor initial;
};
static bool read_cie(const struct dwarf *d, uint64_t offset, struct cie *cie)
{
    struct cursor c = cursor_of(&d->frame, offset);
    uint64_t size = take(&c, 4);
    if (c.bad || size >= 0xfffffff0u || !left(&c, size)) { return false; }
    struct cursor e = {c.p, c.p + size, false};
    if (take(&e, 4) != 0xffffffffu) { return false; }
    unsigned version = (unsigned)take(&e, 1);
    const char *augmentation = cstr(&e);
    if (e.bad || (version != 1 && version != 3 && version != 4) || !augmentation || augmentation[0]) { return false; }
    if (version == 4 && (take(&e, 1) != 8 || take(&e, 1) != 0)) { return false; }
    cie->code_align = uleb(&e);
    cie->data_align = sleb(&e);
    cie->return_register = version == 1 ? (unsigned)take(&e, 1) : (unsigned)uleb(&e);
    cie->initial = e;
    return !e.bad && cie->code_align;
}
struct cfa_state {
    unsigned reg;
    int64_t offset;
    struct dwarf_rule rules[32];
};
/* Execute instructions until the location passes pc. */
static bool run_cfa(
    struct cursor c, const struct cie *cie, uint64_t location, uint64_t pc, struct cfa_state *state,
    const struct cfa_state *initial)
{
    struct cfa_state stack[STATE_DEPTH];
    unsigned depth = 0;
    while (!c.bad && c.p < c.end) {
        unsigned op = (unsigned)take(&c, 1), high = op >> 6, low = op & 63;
        uint64_t reg = 0;
        int64_t value = 0;
        if (high == 1) {
            location += low * cie->code_align;
            if (location > pc) { return true; }
            continue;
        }
        if (high == 2) {
            value = (int64_t)uleb(&c) * cie->data_align;
            if (low < 32) { state->rules[low] = (struct dwarf_rule){DWARF_OFFSET, value}; }
            continue;
        }
        if (high == 3) {
            if (low < 32) { state->rules[low] = initial ? initial->rules[low] : (struct dwarf_rule){DWARF_SAME, 0}; }
            continue;
        }
        switch (op) {
            case 0x00: break;
            case 0x01: location = take(&c, 8); break;
            case 0x02: location += take(&c, 1) * cie->code_align; break;
            case 0x03: location += take(&c, 2) * cie->code_align; break;
            case 0x04: location += take(&c, 4) * cie->code_align; break;
            case 0x05:
                reg = uleb(&c);
                value = (int64_t)uleb(&c) * cie->data_align;
                if (reg < 32) { state->rules[reg] = (struct dwarf_rule){DWARF_OFFSET, value}; }
                break;
            case 0x06:
                reg = uleb(&c);
                if (reg < 32) {
                    state->rules[reg] = initial ? initial->rules[reg] : (struct dwarf_rule){DWARF_SAME, 0};
                }
                break;
            case 0x07:
                reg = uleb(&c);
                if (reg < 32) { state->rules[reg] = (struct dwarf_rule){DWARF_UNDEFINED, 0}; }
                break;
            case 0x08:
                reg = uleb(&c);
                if (reg < 32) { state->rules[reg] = (struct dwarf_rule){DWARF_SAME, 0}; }
                break;
            case 0x09:
                reg = uleb(&c);
                value = (int64_t)uleb(&c);
                if (reg < 32) { state->rules[reg] = (struct dwarf_rule){DWARF_REGISTER, value}; }
                break;
            case 0x0a:
                if (depth == STATE_DEPTH) { return false; }
                stack[depth++] = *state;
                break;
            case 0x0b:
                if (!depth) { return false; }
                *state = stack[--depth];
                break;
            case 0x0c:
                state->reg = (unsigned)uleb(&c);
                state->offset = (int64_t)uleb(&c);
                break;
            case 0x0d: state->reg = (unsigned)uleb(&c); break;
            case 0x0e: state->offset = (int64_t)uleb(&c); break;
            case 0x11:
                reg = uleb(&c);
                value = sleb(&c) * cie->data_align;
                if (reg < 32) { state->rules[reg] = (struct dwarf_rule){DWARF_OFFSET, value}; }
                break;
            case 0x12:
                state->reg = (unsigned)uleb(&c);
                state->offset = sleb(&c) * cie->data_align;
                break;
            case 0x13: state->offset = sleb(&c) * cie->data_align; break;
            case 0x2d: break; /* DW_CFA_AARCH64_negate_ra_state: return addresses are signed */
            default: return false; /* expressions and val_offset are not supported */
        }
        if (location > pc) { return true; }
    }
    return !c.bad;
}
bool dwarf_frame_at(const struct dwarf *d, uint64_t pc, struct dwarf_frame *out)
{
    struct cursor c = cursor_of(&d->frame, 0);
    while (!c.bad && c.p < c.end) {
        uint64_t size = take(&c, 4);
        if (c.bad || size >= 0xfffffff0u || !left(&c, size)) { return false; }
        struct cursor e = {c.p, c.p + size, false};
        c.p += size;
        uint64_t id = take(&e, 4);
        if (id == 0xffffffffu) { continue; } /* a CIE */
        uint64_t location = take(&e, 8), range = take(&e, 8);
        if (e.bad || pc < location || pc - location >= range) { continue; }
        struct cie cie;
        if (!read_cie(d, id, &cie)) { return false; }
        struct cfa_state initial = {.reg = 31};
        for (unsigned i = 0; i < 32; ++i) { initial.rules[i] = (struct dwarf_rule){DWARF_SAME, 0}; }
        if (!run_cfa(cie.initial, &cie, location, UINT64_MAX, &initial, 0)) { return false; }
        struct cfa_state state = initial;
        if (!run_cfa(e, &cie, location, pc, &state, &initial)) { return false; }
        out->cfa_register = state.reg;
        out->cfa_offset = state.offset;
        for (unsigned i = 0; i < 32; ++i) { out->rules[i] = state.rules[i]; }
        return state.reg < 32;
    }
    return false;
}

/* ---- .debug_info ---- */

enum {
    TAG_ARRAY = 0x01,
    TAG_ENUMERATION = 0x04,
    TAG_PARAMETER = 0x05,
    TAG_LEXICAL_BLOCK = 0x0b,
    TAG_MEMBER = 0x0d,
    TAG_POINTER = 0x0f,
    TAG_STRUCTURE = 0x13,
    TAG_TYPEDEF = 0x16,
    TAG_UNION = 0x17,
    TAG_BASE = 0x24,
    TAG_CONST = 0x26,
    TAG_SUBPROGRAM = 0x2e,
    TAG_VARIABLE = 0x34,
    TAG_VOLATILE = 0x35,
    TAG_RESTRICT = 0x37,
    AT_LOCATION = 0x02,
    AT_NAME = 0x03,
    AT_BYTE_SIZE = 0x0b,
    AT_LOW_PC = 0x11,
    AT_HIGH_PC = 0x12,
    AT_MEMBER_LOCATION = 0x38,
    AT_ENCODING = 0x3e,
    AT_FRAME_BASE = 0x40,
    AT_TYPE = 0x49
};
struct unit {
    uint64_t start, end, abbrev; /* .debug_info offsets of the unit and its end; .debug_abbrev offset */
    unsigned version;
};
struct attribute {
    uint64_t name, form, number;
    const char *text;
    struct cursor block; /* exprloc and block forms */
};
struct die {
    uint64_t offset, tag;
    bool children;
    unsigned count;
    struct attribute attributes[16];
};

static bool next_unit(const struct dwarf *d, uint64_t offset, struct unit *u, struct cursor *first)
{
    struct cursor c = cursor_of(&d->info, offset);
    uint64_t size = take(&c, 4);
    if (c.bad || size >= 0xfffffff0u || !left(&c, size)) { return false; }
    u->start = offset;
    u->end = offset + 4 + size;
    u->version = (unsigned)take(&c, 2);
    if (u->version == 5) {
        unsigned type = (unsigned)take(&c, 1), address = (unsigned)take(&c, 1);
        u->abbrev = take(&c, 4);
        if (type != 1 || address != 8) { return false; } /* compile units only */
    } else if (u->version >= 2 && u->version <= 4) {
        u->abbrev = take(&c, 4);
        if (take(&c, 1) != 8) { return false; }
    } else {
        return false;
    }
    *first = (struct cursor){c.p, d->info.data + u->end, c.bad};
    return !c.bad;
}
/* Find an abbreviation's declaration by code. */
static bool
abbreviation(const struct dwarf *d, uint64_t table, uint64_t code, struct cursor *out, uint64_t *tag, bool *children)
{
    struct cursor c = cursor_of(&d->abbrev, table);
    while (!c.bad && c.p < c.end) {
        uint64_t current = uleb(&c);
        if (!current) { return false; }
        uint64_t current_tag = uleb(&c);
        bool has_children = take(&c, 1) != 0;
        if (current == code) {
            *out = c;
            *tag = current_tag;
            *children = has_children;
            return !c.bad;
        }
        for (;;) {
            uint64_t name = uleb(&c), form = uleb(&c);
            if (form == 0x21) { (void)sleb(&c); }
            if (c.bad || (!name && !form)) { break; }
        }
    }
    return false;
}
/* The next n bytes as their own cursor (bad when they do not fit). */
static struct cursor block(struct cursor *c, uint64_t n)
{
    if (!left(c, n)) {
        c->bad = true;
        return (struct cursor){0, 0, true};
    }
    struct cursor b = {c->p, c->p + n, false};
    c->p += n;
    return b;
}
static bool read_form(
    const struct dwarf *d, const struct unit *u, struct cursor *c, uint64_t form, int64_t constant, struct attribute *a)
{
    a->form = form;
    a->number = 0;
    a->text = 0;
    a->block = (struct cursor){0, 0, true};
    switch (form) {
        case 0x01: a->number = take(c, 8); break; /* addr */
        case 0x03: {
            uint64_t n = take(c, 2);
            a->block = block(c, n);
        } break;
        case 0x04: {
            uint64_t n = take(c, 4);
            a->block = block(c, n);
        } break;
        case 0x05: a->number = take(c, 2); break;
        case 0x06: a->number = take(c, 4); break;
        case 0x07: a->number = take(c, 8); break;
        case 0x08: a->text = cstr(c); break;
        case 0x09:
        case 0x18: {
            uint64_t n = uleb(c);
            a->block = block(c, n);
        } break;
        case 0x0a: {
            uint64_t n = take(c, 1);
            a->block = block(c, n);
        } break;
        case 0x0b: a->number = take(c, 1); break;
        case 0x0c: a->number = take(c, 1); break;
        case 0x0d: a->number = (uint64_t)sleb(c); break;
        case 0x0e: a->text = string_at(&d->str, take(c, 4)); break;
        case 0x0f: a->number = uleb(c); break;
        case 0x10: a->number = take(c, 4); break; /* ref_addr: a .debug_info offset */
        case 0x11: a->number = u->start + take(c, 1); break;
        case 0x12: a->number = u->start + take(c, 2); break;
        case 0x13: a->number = u->start + take(c, 4); break;
        case 0x14: a->number = u->start + take(c, 8); break;
        case 0x15: a->number = u->start + uleb(c); break;
        case 0x17: a->number = take(c, 4); break; /* sec_offset */
        case 0x19: a->number = 1; break; /* flag_present */
        case 0x1e: skip(c, 16); break;
        case 0x1f: a->text = string_at(&d->line_str, take(c, 4)); break;
        case 0x20: a->number = take(c, 8); break; /* ref_sig8 */
        case 0x21: a->number = (uint64_t)constant; break;
        case 0x16: {
            uint64_t actual = uleb(c);
            return actual != 0x16 && read_form(d, u, c, actual, constant, a);
        }
        default: return false;
    }
    return !c->bad;
}
/* Read the DIE at *c; false at the end of a sibling list (code 0) or on
 * an error (c->bad). */
static bool read_die(const struct dwarf *d, const struct unit *u, struct cursor *c, struct die *die)
{
    die->offset = (uint64_t)(c->p - d->info.data);
    uint64_t code = uleb(c);
    if (c->bad || !code) { return false; }
    struct cursor spec;
    if (!abbreviation(d, u->abbrev, code, &spec, &die->tag, &die->children)) {
        c->bad = true;
        return false;
    }
    die->count = 0;
    for (;;) {
        uint64_t name = uleb(&spec), form = uleb(&spec);
        int64_t constant = form == 0x21 ? sleb(&spec) : 0;
        if (spec.bad) {
            c->bad = true;
            return false;
        }
        if (!name && !form) { break; }
        struct attribute a = {.name = name};
        if (!read_form(d, u, c, form, constant, &a)) {
            c->bad = true;
            return false;
        }
        if (die->count < 16) { die->attributes[die->count++] = a; }
    }
    return true;
}
static const struct attribute *find(const struct die *die, uint64_t name)
{
    for (unsigned i = 0; i < die->count; ++i) {
        if (die->attributes[i].name == name) { return &die->attributes[i]; }
    }
    return 0;
}
/* Skip a DIE's children. */
static void skip_children(const struct dwarf *d, const struct unit *u, struct cursor *c)
{
    unsigned depth = 1;
    struct die die;
    while (depth && !c->bad && c->p < c->end) {
        if (read_die(d, u, c, &die)) {
            if (die.children) { ++depth; }
        } else if (!c->bad) {
            --depth;
        }
    }
}
static bool pc_range(const struct die *die, uint64_t *low, uint64_t *high)
{
    const struct attribute *l = find(die, AT_LOW_PC), *h = find(die, AT_HIGH_PC);
    if (!l || !h) { return false; }
    *low = l->number;
    *high = h->form == 0x01 ? h->number : l->number + h->number;
    return true;
}
static void add_variable(struct dwarf_function *f, const struct die *die, bool parameter)
{
    const struct attribute *name = find(die, AT_NAME), *location = find(die, AT_LOCATION), *type = find(die, AT_TYPE);
    if (!name || !name->text || f->count == DWARF_VARIABLES) { return; }
    struct dwarf_variable *v = &f->variables[f->count++];
    *v = (struct dwarf_variable){.name = name->text, .parameter = parameter, .type = type ? type->number : 0};
    if (location && !location->block.bad && left(&location->block, 1)) {
        struct cursor e = location->block;
        if (take(&e, 1) == 0x91) { /* DW_OP_fbreg */
            v->offset = sleb(&e);
            v->located = !e.bad && e.p == e.end;
        }
    }
}
/* Gather a subprogram's (or block's) variables at pc into f. */
static void gather(const struct dwarf *d, const struct unit *u, struct cursor *c, uint64_t pc, struct dwarf_function *f)
{
    struct die die;
    while (!c->bad && c->p < c->end && read_die(d, u, c, &die)) {
        if (die.tag == TAG_PARAMETER || die.tag == TAG_VARIABLE) {
            add_variable(f, &die, die.tag == TAG_PARAMETER);
        } else if (die.tag == TAG_LEXICAL_BLOCK && die.children) {
            uint64_t low, high;
            if (!pc_range(&die, &low, &high) || (pc >= low && pc < high)) {
                gather(d, u, c, pc, f);
                continue;
            }
        }
        if (die.children) { skip_children(d, u, c); }
    }
}
bool dwarf_function_at(const struct dwarf *d, uint64_t pc, struct dwarf_function *out)
{
    *out = (struct dwarf_function){0};
    for (uint64_t offset = 0; offset < d->info.size;) {
        struct unit u;
        struct cursor c;
        if (!next_unit(d, offset, &u, &c)) { return false; }
        offset = u.end;
        struct die unit_die;
        if (!read_die(d, &u, &c, &unit_die) || !unit_die.children) { continue; }
        struct die die;
        while (!c.bad && c.p < c.end && read_die(d, &u, &c, &die)) {
            uint64_t low, high;
            if (die.tag == TAG_SUBPROGRAM && pc_range(&die, &low, &high) && pc >= low && pc < high) {
                const struct attribute *name = find(&die, AT_NAME), *base = find(&die, AT_FRAME_BASE);
                out->name = name ? name->text : 0;
                out->low = low;
                out->high = high;
                if (base && !base->block.bad && left(&base->block, 1)) {
                    struct cursor e = base->block;
                    unsigned op = (unsigned)take(&e, 1);
                    if (op == 0x9c) { /* DW_OP_call_frame_cfa */
                        out->cfa_base = true;
                    } else if (op >= 0x70 && op <= 0x8f) { /* DW_OP_breg0..31 */
                        out->base_register = op - 0x70;
                        out->base_offset = sleb(&e);
                    }
                }
                if (die.children) { gather(d, &u, &c, pc, out); }
                return out->name != 0;
            }
            if (die.children) { skip_children(d, &u, &c); }
        }
    }
    return false;
}

/* The unit containing a .debug_info offset. */
static bool unit_of(const struct dwarf *d, uint64_t target, struct unit *u)
{
    for (uint64_t offset = 0; offset < d->info.size;) {
        struct cursor c;
        if (!next_unit(d, offset, u, &c)) { return false; }
        if (target >= u->start && target < u->end) { return true; }
        offset = u->end;
    }
    return false;
}
static bool die_at(const struct dwarf *d, uint64_t offset, struct unit *u, struct die *die, struct cursor *after)
{
    if (!unit_of(d, offset, u)) { return false; }
    struct cursor c = cursor_of(&d->info, offset);
    c.end = d->info.data + u->end;
    if (!read_die(d, u, &c, die)) { return false; }
    if (after) { *after = c; }
    return true;
}
bool dwarf_type(const struct dwarf *d, uint64_t offset, struct dwarf_type *out)
{
    *out = (struct dwarf_type){'?', 0, 0, offset};
    for (unsigned hops = 0; offset && hops < 16; ++hops) {
        struct unit u;
        struct die die;
        if (!die_at(d, offset, &u, &die, 0)) { return false; }
        const struct attribute *name = find(&die, AT_NAME), *size = find(&die, AT_BYTE_SIZE),
                               *type = find(&die, AT_TYPE), *encoding = find(&die, AT_ENCODING);
        if (!out->name && name) { out->name = name->text; }
        out->offset = offset;
        switch (die.tag) {
            case TAG_TYPEDEF:
            case TAG_CONST:
            case TAG_VOLATILE:
            case TAG_RESTRICT: offset = type ? type->number : 0; continue;
            case TAG_POINTER:
                *out = (struct dwarf_type){'p', size ? (unsigned)size->number : 8, out->name, offset};
                return true;
            case TAG_STRUCTURE:
            case TAG_UNION: out->kind = 's'; break;
            case TAG_ARRAY: out->kind = 'a'; break;
            case TAG_ENUMERATION: out->kind = 'e'; break;
            case TAG_BASE: {
                unsigned e = encoding ? (unsigned)encoding->number : 0;
                out->kind = e == 2 ? 'b' : e == 4 ? 'f' : e == 5 ? 'i' : e == 6 || e == 8 ? 'c' : e == 7 ? 'u' : '?';
            } break;
            default: break;
        }
        out->size = size ? (unsigned)size->number : 0;
        return true;
    }
    return false;
}
unsigned dwarf_members(const struct dwarf *d, uint64_t structure, struct dwarf_member *members, unsigned capacity)
{
    struct dwarf_type type;
    if (!dwarf_type(d, structure, &type) || type.kind != 's') { return 0; }
    struct unit u;
    struct die die;
    struct cursor c;
    if (!die_at(d, type.offset, &u, &die, &c) || !die.children) { return 0; }
    unsigned count = 0;
    struct die member;
    while (!c.bad && c.p < c.end && read_die(d, &u, &c, &member)) {
        if (member.tag == TAG_MEMBER && count < capacity) {
            const struct attribute *name = find(&member, AT_NAME), *where = find(&member, AT_MEMBER_LOCATION),
                                   *kind = find(&member, AT_TYPE);
            members[count++] =
                (struct dwarf_member){name ? name->text : 0, where ? where->number : 0, kind ? kind->number : 0};
        }
        if (member.children) { skip_children(d, &u, &c); }
    }
    return count;
}

uint64_t dwarf_symbol(const struct dwarf *d, const char *name, uint64_t *size)
{
    for (uint64_t at = 0; at + 24 <= d->symtab.size; at += 24) {
        struct cursor s = cursor_of(&d->symtab, at);
        uint64_t text = take(&s, 4);
        (void)take(&s, 4);
        uint64_t value = take(&s, 8), bytes = take(&s, 8);
        if (!s.bad && value && same(string_at(&d->strtab, text), name)) {
            if (size) { *size = bytes; }
            return value;
        }
    }
    return 0;
}
