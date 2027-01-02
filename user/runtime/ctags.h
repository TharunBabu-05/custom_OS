#ifndef OUROS_CTAGS_H
#define OUROS_CTAGS_H
/* utags (task 687): a ctags-format index of C sources. It tags function
 * definitions (f), struct (s), union (u) and enum (g) names, enumerators (e),
 * typedefs (t) and macros (d), like Exuberant ctags' C defaults without
 * variables, members and prototypes. The scanner is a lexer with a brace
 * and declarator state machine, not a C parser: it skips comments, strings
 * and #if 0 blocks, follows every other preprocessor branch, and ignores
 * everything inside function bodies and initializers except macros. */
#include <stdbool.h>
#include <stddef.h>

enum { CT_TAGS = 4096, CT_POOL = 262144 };

typedef bool (*ct_write)(void *context, const char *data, size_t bytes);

struct ct_tag {
    unsigned name, name_bytes, file, pattern, pattern_bytes, line;
    char kind;
};

/* The tags of every scanned file, with names, file names and search
 * patterns copied into the pool, so each source can be freed after its
 * scan. */
struct ct_index {
    unsigned count;
    size_t used;
    bool full;
    struct ct_tag tags[CT_TAGS];
    unsigned order[CT_TAGS];
    char pool[CT_POOL];
};

void ct_init(struct ct_index *);
/* Adds the tags of one source. False when the index is full (the tags found
 * before that are kept). */
bool ct_scan(struct ct_index *, const char *file, const char *text, size_t bytes);
/* Writes the tags file, sorted by name, then file, then line: three
 * !_TAG_ header lines, then NAME<TAB>FILE<TAB>ADDRESS;"<TAB>KIND. The
 * address is a /^line$/ search pattern (with \ and / escaped), or the line
 * number with numbers. */
bool ct_emit(struct ct_index *, bool numbers, ct_write, void *context);
#endif
