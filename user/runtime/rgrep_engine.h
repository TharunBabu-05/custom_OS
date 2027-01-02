#ifndef OUROS_RGREP_ENGINE_H
#define OUROS_RGREP_ENGINE_H
/* rgrep (task 707): the matching and output of a recursive grep on the
 * POSIX regex engine, independent of files so host tests can drive it. The
 * program walks the tree and feeds each wanted file's lines here. */
#include "regex.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RG_GLOBS = 4 };

typedef bool (*rg_write)(void *context, const char *data, size_t bytes);

struct rg_options {
    bool extended, icase, invert; /* -E, -i, -v */
    bool numbers, names_only, count; /* -n, -l, -c (-l wins over -c) */
    const char *include[RG_GLOBS]; /* --include globs on base names */
    unsigned includes;
};

struct rgrep {
    regex_t regex;
    struct rg_options options;
    rg_write write;
    void *context;
    const char *path;
    uint64_t line, selected, total; /* in this file; total over all files */
    unsigned files_selected;
};

/* Compiles pattern (BRE, or ERE with extended); 0 or a regcomp error. */
int rg_init(struct rgrep *, const char *pattern, const struct rg_options *, rg_write, void *context);
void rg_free(struct rgrep *);

/* Shell glob match of a whole name, as fnmatch without flags: '*' any
 * string, '?' any byte, "[...]" a set with ranges ("[!...]" its
 * complement; ']' first is literal; a '[' that is not closed is literal). */
bool rg_glob(const char *pattern, const char *name);
/* True when name (a base name) matches an --include glob, or none is given. */
bool rg_wanted(const struct rgrep *, const char *name);
/* True when data holds a NUL byte: such files are skipped, as grep -I does. */
bool rg_binary(const void *data, size_t bytes);

/* Starts a file; path is kept until rg_file_end and printed with its lines. */
void rg_file_begin(struct rgrep *, const char *path);
/* One line without its newline; line[bytes] must be writable (the regex
 * engine needs a terminated string). Returns 1 to go on, 0 when the rest
 * of the file cannot change the output (-l printed the name), -1 when a
 * write failed. A NUL inside the line ends what is searched. */
int rg_line(struct rgrep *, char *line, size_t bytes);
/* Writes the count for -c; false when the write failed. */
bool rg_file_end(struct rgrep *);
#endif
