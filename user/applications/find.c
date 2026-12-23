#include "dir_walk.h"

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool matches(const char *name, const char *pattern)
{
    const char *star = 0, *retry = 0;
    while (*name) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = name;
        } else if (*pattern == '?' || *pattern == *name) {
            ++pattern;
            ++name;
        } else {
            if (!star) { return false; }
            pattern = star;
            name = ++retry;
        }
    }
    while (*pattern == '*') { ++pattern; }
    return !*pattern;
}

struct find_options {
    const char *pattern;
    unsigned type;
};

static bool show(const char *path, const char *name, const struct uos_entry *entry, void *context)
{
    const struct find_options *options = context;
    if ((options->type && entry->type != options->type) || (options->pattern && !matches(name, options->pattern))) {
        return true;
    }
    size_t bytes = uos_length(path);
    return uos_write(path, bytes) == (int64_t)bytes && uos_write("\n", 1) == 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char path[DIR_WALK_PATH_BYTES] = ".", option[DIR_WALK_PATH_BYTES], pattern[128];
    struct find_options options = {0};
    unsigned i = 1;
    if (argc > 1) {
        if (uos_arg(i, option, sizeof(option)) <= 0) { goto usage; }
        if (option[0] != '-') {
            if (uos_arg(i++, path, sizeof(path)) <= 0) { goto usage; }
        }
    }
    while (i < argc) {
        if (uos_arg(i++, option, sizeof(option)) <= 0 || i >= argc) { goto usage; }
        if (same(option, "-name") && !options.pattern) {
            if (uos_arg(i++, pattern, sizeof(pattern)) <= 0) { goto usage; }
            options.pattern = pattern;
        } else if (same(option, "-type") && !options.type) {
            char type[2];
            if (uos_arg(i++, type, sizeof(type)) != 1 || (type[0] != 'f' && type[0] != 'd')) { goto usage; }
            options.type = type[0] == 'f' ? UOS_FILE : UOS_DIRECTORY;
        } else {
            goto usage;
        }
    }
    enum dir_walk_result result = dir_walk(path, show, &options);
    if (result == DIR_WALK_OK) { return 0; }
    if (result != DIR_WALK_STOP) {
        uos_puts("find: ");
        uos_puts(dir_walk_error(result));
    }
    return 1;
usage:
    uos_puts("Usage: find [path] [-name pattern] [-type f|d]\n");
    return 2;
}
