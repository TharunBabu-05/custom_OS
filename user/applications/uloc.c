/* uloc [-f] [PATH...] (task 688): blank, comment and code lines per
 * language (C, assembly, Python, PowerShell, shell, Markdown) in the files
 * under each PATH (default "."). -f also prints each counted file. */
#include "dir_walk.h"
#include "libc.h"
#include "sloc.h"

struct walk {
    struct sl_counts totals[SL_LANGUAGES];
    bool per_file, failed;
};

static struct sl_file file;

static bool visit(const char *path, const char *name, const struct uos_entry *entry, void *context)
{
    struct walk *w = context;
    enum sl_language language = sl_language(name);
    if (entry->type != UOS_FILE || language == SL_LANGUAGES) { return true; }
    int64_t input = uos_open(path, UOS_READ);
    if (input < 0) {
        printf("uloc: %s: cannot open\n", path);
        w->failed = true;
        return true;
    }
    sl_begin(&file, language);
    char buffer[512];
    int64_t n;
    while ((n = uos_read((uint64_t)input, buffer, sizeof(buffer))) > 0) { sl_feed(&file, buffer, (size_t)n); }
    (void)uos_close((uint64_t)input);
    if (n < 0) {
        printf("uloc: %s: read failed\n", path);
        w->failed = true;
        return true;
    }
    struct sl_counts one = {0};
    sl_end(&file, &one);
    struct sl_counts *t = &w->totals[language];
    t->files += one.files;
    t->blank += one.blank;
    t->comment += one.comment;
    t->code += one.code;
    if (w->per_file) {
        printf(
            "%-10s %7llu %7llu %7llu  %s\n", sl_name(language), (unsigned long long)one.blank,
            (unsigned long long)one.comment, (unsigned long long)one.code, path);
    }
    return true;
}

static void row(const char *name, const struct sl_counts *c)
{
    printf(
        "%-10s %6llu %7llu %7llu %7llu\n", name, (unsigned long long)c->files, (unsigned long long)c->blank,
        (unsigned long long)c->comment, (unsigned long long)c->code);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static struct walk w;
    unsigned at = 1;
    char path[DIR_WALK_PATH_BYTES];
    if (argc > 1 && uos_arg(1, path, sizeof(path)) == 2 && !strcmp(path, "-f")) {
        w.per_file = true;
        at = 2;
    }
    for (unsigned a = at; a < (argc > at ? (unsigned)argc : at + 1); ++a) {
        if (a < argc) {
            if (uos_arg(a, path, sizeof(path)) <= 0 || path[0] == '-') {
                uos_puts("Usage: uloc [-f] [PATH...]\n");
                return 2;
            }
        } else {
            strlcpy(path, ".", sizeof(path));
        }
        enum dir_walk_result result = dir_walk(path, visit, &w);
        if (result != DIR_WALK_OK) {
            printf("uloc: %s: %s", path, dir_walk_error(result));
            return 1;
        }
    }
    printf("%-10s %6s %7s %7s %7s\n", "language", "files", "blank", "comment", "code");
    struct sl_counts sum = {0};
    for (unsigned l = 0; l < SL_LANGUAGES; ++l) {
        const struct sl_counts *c = &w.totals[l];
        if (!c->files) { continue; }
        row(sl_name(l), c);
        sum.files += c->files;
        sum.blank += c->blank;
        sum.comment += c->comment;
        sum.code += c->code;
    }
    row("total", &sum);
    return w.failed ? 1 : 0;
}
