#ifndef OUROS_FILESPLIT_H
#define OUROS_FILESPLIT_H
/* Engines of split and csplit (task 662), independent of files so host
 * tests can drive them. Pieces are numbered from 0; open() starts piece
 * index (the caller closes the previous one) and write() appends to it. */
#include "regex.h"
#include <stdbool.h>
#include <stddef.h>

enum { FS_LINE_BYTES = 4096, FS_PATTERNS = 16 };

typedef bool (*fs_open)(void *context, unsigned index);
typedef bool (*fs_write)(void *context, const char *data, size_t bytes);
/* A line without its newline, and whether one followed: 1, 0 at the end, -1 on an error. */
typedef int (*fs_read_line)(void *context, char *line, size_t *bytes, bool *newline);
/* Up to capacity bytes: the count, 0 at the end, -1 on an error. */
typedef long (*fs_read)(void *context, char *data, size_t capacity);

struct fs_io {
    fs_read_line read_line;
    fs_read read;
    fs_open open;
    fs_write write;
    void *context;
};

/* The suffix of piece index: length letters (aa, ab, ...) or digits.
 * False when index needs more than length characters. */
bool fs_suffix(unsigned index, unsigned length, bool numeric, char *out);

/* split: pieces of lines lines or bytes bytes. Returns 0, 1 on a read
 * error or 2 on an output error. */
int fs_split_lines(const struct fs_io *, unsigned long lines);
int fs_split_bytes(const struct fs_io *, unsigned long bytes);

/* csplit operands: N (split before line N), /RE/[+N] (split at the
 * matching line, N lines later), %RE%[+N] (skip to it) and {N} (repeat the
 * previous operand N more times). */
struct fs_pattern {
    char kind; /* 'l' line, '/' split at RE, '%' skip to RE */
    unsigned long line;
    long offset;
    unsigned repeat;
    regex_t re;
};
struct fs_patterns {
    struct fs_pattern items[FS_PATTERNS];
    unsigned count;
    char error[80];
};
bool fs_csplit_parse(struct fs_patterns *, const char *const *operands, unsigned count);
void fs_csplit_free(struct fs_patterns *);
/* Returns 0, 1 on a read error or an operand that matched nothing (error
 * set), or 2 on an output error. */
int fs_csplit(struct fs_patterns *, const struct fs_io *);
#endif
