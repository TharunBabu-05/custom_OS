#ifndef OUROS_DWARF_LINE_H
#define OUROS_DWARF_LINE_H
#include "elf_symbols.h"

/* Read the bounded DWARF v2-v4 line program of an ELF64 executable. */
struct line_reader {
    const unsigned char *p, *end;
    bool bad;
};
struct dwarf_location {
    uint64_t line;
    const unsigned char *file;
};

static uint64_t line_uint(struct line_reader *r, unsigned bytes)
{
    if (r->bad || bytes > (size_t)(r->end - r->p)) {
        r->bad = true;
        return 0;
    }
    uint64_t value = le(r->p, bytes);
    r->p += bytes;
    return value;
}
static uint64_t line_leb(struct line_reader *r, bool sign)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        uint64_t byte = line_uint(r, 1);
        if (r->bad || (shift == 63 && (sign ? byte != 0 && byte != 127 : byte > 1))) { break; }
        value |= (byte & 127) << shift;
        if (!(byte & 128)) {
            if (sign && (byte & 64) && shift < 63) { value |= UINT64_MAX << (shift + 7); }
            return value;
        }
    }
    r->bad = true;
    return 0;
}
static const unsigned char *line_string(struct line_reader *r)
{
    const unsigned char *s = r->p, *end = memchr(s, 0, (size_t)(r->end - s));
    if (r->bad || !end) {
        r->bad = true;
        return NULL;
    }
    r->p = end + 1;
    return s;
}
static struct blob line_section(struct blob file)
{
    const unsigned char *h = at(file, 0, 64);
    if (!h || le(h + 58, 2) != 64) { return (struct blob){0}; }
    uint64_t size = le(h + 60, 2), names = le(h + 62, 2);
    const unsigned char *sections = at(file, le(h + 40, 8), size * 64);
    if (!sections || names >= size) { return (struct blob){0}; }
    const unsigned char *strings = sections + names * 64;
    struct blob table = {at(file, le(strings + 24, 8), le(strings + 32, 8)), (size_t)le(strings + 32, 8)};
    if (!table.data) { return (struct blob){0}; }
    for (uint64_t i = 0; i < size; ++i) {
        const unsigned char *section = sections + i * 64;
        uint64_t offset = le(section, 4), bytes = le(section + 32, 8);
        const unsigned char *name = at(table, offset, sizeof(".debug_line"));
        if (name && !memcmp(name, ".debug_line", sizeof(".debug_line"))) {
            return (struct blob){at(file, le(section + 24, 8), bytes), (size_t)bytes};
        }
    }
    return (struct blob){0};
}
static struct dwarf_location line_unit(struct line_reader unit, uint64_t pc)
{
    enum { FILES = 128 };
    const unsigned char *files[FILES];
    unsigned file_count = 0;
    unsigned version = (unsigned)line_uint(&unit, 2);
    uint64_t header = line_uint(&unit, 4);
    if (version < 2 || version > 4 || unit.bad || header > (size_t)(unit.end - unit.p)) {
        return (struct dwarf_location){0};
    }
    struct line_reader head = {unit.p, unit.p + header, false};
    unit.p = head.end;
    unsigned minimum = (unsigned)line_uint(&head, 1);
    unsigned max_ops = version == 4 ? (unsigned)line_uint(&head, 1) : 1;
    (void)line_uint(&head, 1);
    int base = (int8_t)line_uint(&head, 1);
    unsigned range = (unsigned)line_uint(&head, 1), standard = (unsigned)line_uint(&head, 1);
    if (head.bad || !minimum || max_ops != 1 || !range || !standard || standard - 1 > (size_t)(head.end - head.p)) {
        return (struct dwarf_location){0};
    }
    const unsigned char *operands = head.p;
    head.p += standard - 1;
    const unsigned char *s;
    while ((s = line_string(&head)) && *s) {}
    while ((s = line_string(&head)) && *s) {
        if (file_count == FILES) { return (struct dwarf_location){0}; }
        for (unsigned i = 0; i < 3; ++i) { (void)line_leb(&head, false); }
        if (!safe_name((struct blob){s, (size_t)(head.end - s)}, 0)) { return (struct dwarf_location){0}; }
        files[file_count++] = s;
    }
    if (head.bad) { return (struct dwarf_location){0}; }
    uint64_t address = 0, line = 1, file = 1, last_address = 0;
    struct dwarf_location last = {0};
    while (!unit.bad && unit.p < unit.end) {
        unsigned op = (unsigned)line_uint(&unit, 1);
        bool emit = false, finish = false;
        if (!op) {
            uint64_t length = line_leb(&unit, false);
            if (unit.bad || !length || length > (size_t)(unit.end - unit.p)) { break; }
            struct line_reader ext = {unit.p, unit.p + length, false};
            unit.p = ext.end;
            unsigned code = (unsigned)line_uint(&ext, 1);
            if (code == 1) { emit = finish = true; }
            if (code == 2 && length == 9) { address = line_uint(&ext, 8); }
            if (code == 3) { return (struct dwarf_location){0}; } /* dynamic file tables */
        } else if (op >= standard) {
            unsigned adjustment = op - standard;
            address += (adjustment / range) * minimum;
            line += (uint64_t)(base + (int)(adjustment % range));
            emit = true;
        } else {
            switch (op) {
                case 1: emit = true; break;
                case 2: address += line_leb(&unit, false) * minimum; break;
                case 3: line += line_leb(&unit, true); break;
                case 4: file = line_leb(&unit, false); break;
                case 8: address += ((255 - standard) / range) * minimum; break;
                case 9: address += line_uint(&unit, 2); break;
                default:
                    for (unsigned n = 0; n < operands[op - 1]; ++n) { (void)line_leb(&unit, false); }
                    break;
            }
        }
        if (!emit || unit.bad) { continue; }
        if (last.file && pc >= last_address && pc < address) { return last; }
        last_address = address;
        last = (!finish && file && file <= file_count && line > 0 && line <= UINT32_MAX)
            ? (struct dwarf_location){line, files[file - 1]}
            : (struct dwarf_location){0};
        if (finish) {
            address = 0;
            line = file = 1;
        }
    }
    return (struct dwarf_location){0};
}
static struct dwarf_location dwarf_line(struct blob elf, uint64_t pc)
{
    struct blob bytes = line_section(elf);
    if (!bytes.data) { return (struct dwarf_location){0}; }
    struct line_reader input = {bytes.data, bytes.data + bytes.size, false};
    while (input.p < input.end) {
        uint64_t length = line_uint(&input, 4);
        if (input.bad || !length || length > (size_t)(input.end - input.p)) { break; }
        struct dwarf_location result = line_unit((struct line_reader){input.p, input.p + length, false}, pc);
        if (result.file) { return result; }
        input.p += length;
    }
    return (struct dwarf_location){0};
}
#endif
