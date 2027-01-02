#ifndef OUROS_SHUTIL_H
#define OUROS_SHUTIL_H
/* Engines of small POSIX utilities (task 624), independent of files so host
 * tests can drive them: the printf formatter, seq and the xargs reader. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*shutil_write)(void *context, const char *data, size_t bytes);

/* printf(1): formats args with format, reusing it while arguments remain.
 * Conversions: d i u o x X c s b e E f F g G and %%, with the flags -+ #0,
 * a width and a precision (numbers or *). Escapes: \\ \a \b \f \n \r \t \v
 * \" \' and \NNN; \c in the format or a %b argument stops all output.
 * Returns 0, 1 when an argument was not a valid number (a message is
 * written to diagnostics), or 2 on a write error or a bad format. */
int shutil_printf(
    const char *format, const char *const *args, unsigned count, shutil_write out, void *context,
    shutil_write diagnostics);

/* seq(1): first, increment and last are decimal numbers. Values are exact:
 * they are scaled by the largest number of fraction digits among them. With
 * pad, integer parts are zero-padded to one width. Returns 0, 1 for a bad
 * operand or a zero increment, or 2 on a write error. */
int shutil_seq(
    const char *first, const char *increment, const char *last, const char *separator, bool pad, shutil_write out,
    void *context);

/* The xargs reader: POSIX words (blanks separate them; quotes and
 * backslashes escape), NUL-terminated items (-0) or whole lines (-I). */
enum shutil_xargs_mode { XARGS_WORDS, XARGS_NUL, XARGS_LINES };
typedef int (*shutil_getc)(void *context); /* a byte, or -1 at the end */
/* Returns 1 with the next item, 0 at the end, or -1 for an unterminated
 * quote or an item longer than capacity - 1. */
int shutil_xargs_next(enum shutil_xargs_mode, shutil_getc, void *context, char *item, size_t capacity);
#endif
