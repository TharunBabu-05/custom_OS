
#include "native_object.h"

enum { OBJECTS = 32, INPUT_BYTES = 4 * OBJ_MAX, GLOBALS = 512 };
struct module {
    struct obj_view view;
    uint32_t offset[64];
    bool selected;
};
struct global {
    struct obj_symbol symbol;
    unsigned module;
};
static struct native_image image;
static struct module modules[OBJECTS];
static struct global globals[GLOBALS];
static unsigned module_count, global_count;
static unsigned char input[INPUT_BYTES];
static size_t used;

static const struct global *definition(const char *name)
{
    for (unsigned i = 0; i < global_count; ++i) {
        if (!strcmp(name, globals[i].symbol.name)) { return &globals[i]; }
    }
    return NULL;
}

static bool select_module(unsigned index)
{
    struct module *m = &modules[index];
    for (unsigned i = 1; i < m->view.symbols; ++i) {
        struct obj_symbol s;
        if (!obj_symbol(&m->view, i, &s)) { return false; }
        if (!s.global || s.section == OBJ_UNDEF) { continue; }
        if (global_count == GLOBALS || definition(s.name)) {
            printf("uld: duplicate symbol %s\n", s.name);
            return false;
        }
        if (s.section != OBJ_ABS && obj_kind(obj_section(&m->view, s.section)) < 0) { return false; }
        globals[global_count++] = (struct global){s, index};
    }
    m->selected = true;
    return true;
}

static bool add(const unsigned char *data, size_t bytes, bool direct)
{
    if (module_count == OBJECTS || !obj_open(&modules[module_count].view, data, bytes)) { return false; }
    unsigned index = module_count++;
    return !direct || select_module(index);
}

static bool read_input(const char *path)
{
    size_t bytes;
    unsigned char *data = input + used;
    if (!dev_read(path, data, sizeof(input) - used, &bytes) || !bytes) { return false; }
    used += bytes;
    if (bytes < 8 || memcmp(data, "!<arch>\n", 8)) { return add(data, bytes, true); }
    size_t at = 8;
    while (at < bytes) {
        char name[17];
        const unsigned char *member;
        size_t n;
        if (!ar_next(data, bytes, &at, name, &member, &n)) { return false; }
        if (!strcmp(name, "/") || !strcmp(name, "//") || !strcmp(name, "/SYM64/")) { continue; }
        if (!add(member, n, false)) { return false; }
    }
    return true;
}

static bool wants(const struct module *m, const char *name)
{
    for (unsigned i = 1; i < m->view.symbols; ++i) {
        struct obj_symbol s;
        if (obj_symbol(&m->view, i, &s) && s.global && s.section == OBJ_UNDEF && !strcmp(s.name, name)) { return true; }
    }
    return false;
}

static bool extraction(const char *entry)
{
    bool more;
    do {
        more = false;
        for (unsigned i = 0; i < module_count; ++i) {
            struct module *m = &modules[i];
            if (m->selected) { continue; }
            for (unsigned j = 1; j < m->view.symbols; ++j) {
                struct obj_symbol s;
                if (!obj_symbol(&m->view, j, &s) || !s.global || s.section == OBJ_UNDEF || definition(s.name)) {
                    continue;
                }
                bool needed = !strcmp(s.name, entry);
                for (unsigned k = 0; k < module_count && !needed; ++k) {
                    needed = modules[k].selected && wants(&modules[k], s.name);
                }
                if (!needed) { continue; }
                if (!select_module(i)) { return false; }
                more = true;
                break;
            }
        }
    } while (more);
    return true;
}

static bool layout(void)
{
    for (unsigned i = 0; i < module_count; ++i) {
        struct module *m = &modules[i];
        if (!m->selected) { continue; }
        for (unsigned j = 1; j < m->view.sections; ++j) {
            struct obj_section s = obj_section(&m->view, j);
            int kind = obj_kind(s);
            if (kind < 0 || !s.size) { continue; }
            unsigned align = s.align ? (unsigned)s.align : 1;
            if (kind == NATIVE_TEXT && align < 4) { align = 4; }
            uint64_t va = native_address(&image, (unsigned)kind, image.size[kind]);
            if (s.size > NATIVE_SECTION_MAX ||
                !native_emit(&image, (unsigned)kind, NULL, (size_t)((0 - va) & (align - 1)))) {
                return false;
            }
            m->offset[j] = (uint32_t)image.size[kind];
            const void *data = kind == NATIVE_BSS ? NULL : m->view.data + s.offset;
            if (!native_emit(&image, (unsigned)kind, data, (size_t)s.size)) { return false; }
        }
    }
    return true;
}

static bool address(const struct module *m, const struct obj_symbol *s, uint64_t *out)
{
    if (s->section == OBJ_ABS) {
        *out = s->value;
        return true;
    }
    if (s->section == OBJ_UNDEF) {
        const struct global *g = definition(s->name);
        if (!g) {
            printf("uld: undefined symbol %s\n", s->name);
            return false;
        }
        m = &modules[g->module];
        s = &g->symbol;
        if (s->section == OBJ_ABS) {
            *out = s->value;
            return true;
        }
    }
    struct obj_section section = obj_section(&m->view, s->section);
    int kind = obj_kind(section);
    if (kind < 0 || !section.size) { return false; }
    *out = native_address(&image, (unsigned)kind, m->offset[s->section] + s->value);
    return true;
}

static bool relocate(const struct module *m)
{
    for (unsigned i = 1; i < m->view.sections; ++i) {
        struct obj_section s = obj_section(&m->view, i);
        if (s.type != 4 || !s.size) { continue; }
        struct obj_section target = obj_section(&m->view, s.info);
        int kind = obj_kind(target);
        if (kind == -1) { continue; }
        if (kind < 0 || kind == NATIVE_BSS) { return false; }
        for (size_t at = 0; at < s.size; at += 24) {
            const unsigned char *r = m->view.data + s.offset + at;
            uint64_t offset = obj_get(r, 8), raw = obj_get(r + 8, 8), symbol_value;
            unsigned type = (uint32_t)raw, bytes = type == OBJ_ABS64 ? 8 : 4;
            struct obj_symbol sym;
            if (offset > target.size || bytes > target.size - offset || (kind == NATIVE_TEXT && offset % 4) ||
                !obj_symbol(&m->view, (unsigned)(raw >> 32), &sym) || !address(m, &sym, &symbol_value)) {
                return false;
            }
            size_t dest = m->offset[s.info] + (size_t)offset;
            if (!obj_patch(
                    image.data[kind] + dest, type, symbol_value, (int64_t)obj_get(r + 16, 8),
                    native_address(&image, (unsigned)kind, dest))) {
                printf("uld: unsupported or out-of-range relocation %u\n", type);
                return false;
            }
        }
    }
    return true;
}

int app_main(void)
{
    char option[DEV_PATH], output[DEV_PATH], entry[OBJ_NAME] = "_start";
    unsigned argc = uos_argc(), first = 3;
    if (argc < 4 || uos_arg(1, option, sizeof(option)) <= 0 || strcmp(option, "-o") ||
        uos_arg(2, output, sizeof(output)) <= 0 || !dev_data_path(output)) {
        goto usage;
    }
    if (uos_arg(3, option, sizeof(option)) > 0 && !strcmp(option, "-e")) {
        if (argc < 6 || uos_arg(4, entry, sizeof(entry)) <= 0) { goto usage; }
        first = 5;
    }
    for (unsigned i = first; i < argc; ++i) {
        if (uos_arg(i, option, sizeof(option)) <= 0 || !read_input(option)) {
            uos_puts("uld: invalid or oversized input\n");
            return 1;
        }
    }
    if (!extraction(entry) || !layout()) {
        uos_puts("uld: symbol or segment layout failed\n");
        return 1;
    }
    for (unsigned i = 0; i < module_count; ++i) {
        if (modules[i].selected && !relocate(&modules[i])) {
            uos_puts("uld: relocation failed\n");
            return 1;
        }
    }
    const struct global *g = definition(entry);
    uint64_t start;
    const uint64_t text = native_address(&image, NATIVE_TEXT, 0);
    if (!g || !address(&modules[g->module], &g->symbol, &start) || start < text ||
        start - text >= image.size[NATIVE_TEXT] || !native_elf(&image, (size_t)(start - text), output)) {
        uos_puts("uld: invalid entry or output could not be published\n");
        return 1;
    }
    return 0;
usage:
    uos_puts("Usage: uld -o /data/PROGRAM.ELF [-e SYMBOL] OBJECT [OBJECT | ARCHIVE] ...\n");
    return 2;
}
