#ifndef OUROS_ELF_SYMBOLS_H
#define OUROS_ELF_SYMBOLS_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
struct blob {
    const unsigned char *data;
    size_t size;
};
static uint64_t le(const unsigned char *p, unsigned count)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < count; ++i) { n |= (uint64_t)p[i] << (8 * i); }
    return n;
}
static const unsigned char *at(struct blob b, uint64_t offset, uint64_t count)
{ return offset <= b.size && count <= b.size - offset ? b.data + offset : NULL; }

struct symbol {
    const unsigned char *name;
    uint64_t delta;
};
static const unsigned char *safe_name(struct blob strings, uint64_t offset)
{
    for (unsigned i = 0; i < 128; ++i) {
        const unsigned char *c = at(strings, offset + i, 1);
        if (!c) { break; }
        if (!*c) { return i ? strings.data + offset : NULL; }
        if (*c < ' ' || *c > '~') { break; }
    }
    return NULL;
}

static struct symbol find_symbol(struct blob table, uint64_t pc)
{
    struct symbol found = {0};
    if (table.size >= 8 && !memcmp(table.data, "OSYM", 4)) {
        uint64_t n = le(table.data + 4, 4);
        if (!at(table, 8, 16 * n)) { return found; }
        struct blob strings = {table.data + 8 + 16 * n, table.size - 8 - 16 * n};
        for (uint64_t i = 0; i < n; ++i) {
            const unsigned char *r = table.data + 8 + 16 * i;
            uint64_t address = le(r, 8);
            if (pc >= address && pc - address < le(r + 8, 4) && (!found.name || pc - address < found.delta)) {
                const unsigned char *name = safe_name(strings, le(r + 12, 4));
                if (name) { found = (struct symbol){name, pc - address}; }
            }
        }
        return found;
    }
    const unsigned char *h = at(table, 0, 64);
    if (!h || memcmp(h, "\177ELF\2\1\1", 7) || le(h + 18, 2) != 183 || le(h + 58, 2) != 64) { return found; }
    uint64_t off = le(h + 40, 8), count = le(h + 60, 2);
    const unsigned char *sections = at(table, off, 64 * count);
    if (!sections) { return found; }
    for (uint64_t s = 0; s < count; ++s) {
        const unsigned char *sh = sections + 64 * s;
        uint64_t kind = le(sh + 4, 4), bytes = le(sh + 32, 8), link = le(sh + 40, 4);
        if ((kind != 2 && kind != 11) || le(sh + 56, 8) != 24 || bytes % 24 || link >= count) { continue; }
        const unsigned char *row = at(table, le(sh + 24, 8), bytes), *str = sections + 64 * link;
        uint64_t names = le(str + 32, 8);
        const unsigned char *strings = at(table, le(str + 24, 8), names);
        if (!row || !strings || le(str + 4, 4) != 3) { continue; }
        for (uint64_t i = 0; i < bytes / 24; ++i, row += 24) {
            uint64_t address = le(row + 8, 8);
            if ((row[4] & 15) != 2 || !le(row + 6, 2) || pc < address || pc - address >= le(row + 16, 8) ||
                (found.name && pc - address >= found.delta)) {
                continue;
            }
            const unsigned char *name = safe_name((struct blob){strings, (size_t)names}, le(row, 4));
            if (name) { found = (struct symbol){name, pc - address}; }
        }
    }
    return found;
}

#endif
