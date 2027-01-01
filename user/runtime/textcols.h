#ifndef OUROS_TEXTCOLS_H
#define OUROS_TEXTCOLS_H
/* Engines of the POSIX column and line tools (task 625), independent of
 * files so host tests can drive them: paste, join, comm, fold, nl, expand
 * and rev. tac needs only the program. */
#include <stdbool.h>
#include <stddef.h>

enum { TC_LINE_BYTES = 4096, TC_SOURCES = 7, TC_GROUP = 32, TC_STOPS = 32, TC_FIELDS = 256 };

typedef bool (*tc_write)(void *context, const char *data, size_t bytes);
/* Reads the next line of source into line (TC_LINE_BYTES) without its
 * newline: 1 for a line, 0 at the end, -1 on an error. */
typedef int (*tc_read)(void *context, unsigned source, char *line, size_t *bytes);

struct tc_io {
    tc_read read;
    tc_write write;
    void *context;
};

/* paste: delimiters cycle between columns; "\n", "\t", "\\" and "\0"
 * (none) are escapes in the list. serial joins each source's lines. */
int tc_paste(const struct tc_io *, unsigned sources, const char *delimiters, bool serial);

/* join two sorted sources on fields field1 and field2 (1-based). With
 * separator 0, runs of blanks separate fields and output uses a space.
 * unpaired is 0, 1 or 2: also print unpairable lines of that source.
 * Returns 1 for a read error, more than TC_FIELDS fields on a line or more
 * than TC_GROUP lines of source 2 with one key. */
int tc_join(const struct tc_io *, unsigned field1, unsigned field2, char separator, unsigned unpaired);

/* comm: suppress is a bit mask of columns 1, 2 and 3 (bits 0-2). */
int tc_comm(const struct tc_io *, unsigned suppress);

/* fold one line to width columns (tabs advance to the next multiple of
 * 8), breaking after the last blank with spaces. */
bool tc_fold(const char *line, size_t bytes, unsigned width, bool spaces, tc_write, void *context);

/* expand one line: stops holds tab stops in increasing order; a single
 * stop is a repeating interval. Past the last listed stop a tab is a space. */
bool tc_expand(const char *line, size_t bytes, const unsigned *stops, unsigned count, tc_write, void *context);

/* rev one line, keeping UTF-8 sequences whole. */
bool tc_rev(const char *line, size_t bytes, tc_write, void *context);

/* nl: style 'a' (all lines), 't' (non-empty) or 'n' (none); format "ln",
 * "rn" or "rz". */
struct tc_nl {
    char style, format[3];
    unsigned width;
    const char *separator;
    long next, increment;
};
bool tc_nl_line(struct tc_nl *, const char *line, size_t bytes, tc_write, void *context);
#endif
