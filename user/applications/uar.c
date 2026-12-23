
#include "native_object.h"

static unsigned char archive[OBJ_MAX], input[OBJ_MAX], names[OBJ_MAX];
static uint32_t offsets[OBJ_SYMBOLS];

static void be32(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(value >> (24 - i * 8)); }
}

static bool create(const char *path, unsigned argc)
{
    size_t at = 8, strings = 0;
    unsigned symbols = 0;
    memcpy(archive, "!<arch>\n", 8);
    for (unsigned i = 3; i < argc; ++i) {
        char member[DEV_PATH];
        size_t bytes;
        struct obj_view object;
        if (uos_arg(i, member, sizeof(member)) <= 0 || !dev_read(member, input, sizeof(input), &bytes) ||
            !obj_open(&object, input, bytes)) {
            return false;
        }
        const char *slash = strrchr(member, '/');
        const char *name = slash ? slash + 1 : member;
        size_t len = strlen(name);
        if (!len || len > 15 || strchr(name, ' ') || at > sizeof(archive) - 60 ||
            bytes + (bytes & 1) > sizeof(archive) - at - 60) {
            return false;
        }
        for (unsigned j = 1; j < object.symbols; ++j) {
            struct obj_symbol symbol;
            if (!obj_symbol(&object, j, &symbol)) { return false; }
            if (!symbol.global || symbol.section == OBJ_UNDEF) { continue; }
            size_t n = strlen(symbol.name) + 1;
            if (symbols == OBJ_SYMBOLS || n > sizeof(names) - strings) { return false; }
            offsets[symbols++] = (uint32_t)at;
            memcpy(names + strings, symbol.name, n);
            strings += n;
        }
        ar_header(archive + at, name, bytes);
        memcpy(archive + at + 60, input, bytes);
        if (bytes & 1) { archive[at + 60 + bytes] = '\n'; }
        at += 60 + bytes + (bytes & 1);
    }
    size_t index = 4 + symbols * 4 + strings, prefix = 60 + index + (index & 1);
    if (prefix > sizeof(archive) - at) { return false; }
    memmove(archive + 8 + prefix, archive + 8, at - 8);
    ar_header(archive + 8, "/", index);
    be32(archive + 68, symbols);
    for (unsigned i = 0; i < symbols; ++i) { be32(archive + 72 + i * 4, offsets[i] + (uint32_t)prefix); }
    memcpy(archive + 72 + symbols * 4, names, strings);
    if (index & 1) { archive[68 + index] = '\n'; }
    at += prefix;
    return uos_replace(path, archive, at) == (int64_t)at;
}

int app_main(void)
{
    char op[8], path[DEV_PATH];
    unsigned argc = uos_argc();
    if (argc < 3 || uos_arg(1, op, sizeof(op)) <= 0 || uos_arg(2, path, sizeof(path)) <= 0) { goto usage; }
    if (!strcmp(op, "-c") && argc > 3 && dev_data_path(path)) {
        if (create(path, argc)) { return 0; }
        uos_puts("uar: invalid object/member name or archive too large\n");
        return 1;
    }
    if (!strcmp(op, "-t") && argc == 3) {
        size_t bytes, at = 8, n;
        const unsigned char *data;
        char name[17];
        if (dev_read(path, archive, sizeof(archive), &bytes) && bytes >= 8 && !memcmp(archive, "!<arch>\n", 8)) {
            while (at < bytes && ar_next(archive, bytes, &at, name, &data, &n)) {
                if (name[0] != '/') {
                    size_t len = strlen(name);
                    if (len && name[len - 1] == '/') { name[len - 1] = 0; }
                    printf("%s\n", name);
                }
            }
            if (at == bytes) { return 0; }
        }
        uos_puts("uar: invalid archive\n");
        return 1;
    }
usage:
    uos_puts("Usage: uar -c /data/LIB.a OBJECT... | uar -t ARCHIVE\n");
    return 2;
}
