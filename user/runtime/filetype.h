#ifndef OUROS_FILETYPE_H
#define OUROS_FILETYPE_H
/* Engines of file and strings (task 664). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { FT_PROBE_BYTES = 4096 };

/* Describes data, the first bytes of a file (up to FT_PROBE_BYTES), in the
 * style of file(1): "ELF 64-bit LSB executable, ARM aarch64", "PNG image
 * data, 640 x 480", "ASCII text", "data". */
void ft_identify(const unsigned char *data, size_t bytes, char *out, size_t capacity);

typedef bool (*ft_write)(void *context, const char *data, size_t bytes);

/* strings: runs of at least min printable characters (and tabs), each on
 * its own line, optionally preceded by its offset in radix 'd', 'o' or
 * 'x' (0 for none). Feed the input in pieces; end() finishes a last run. */
struct ft_strings {
    unsigned min;
    char radix;
    char pending[256];
    size_t length;
    uint64_t offset, start;
};
void ft_strings_init(struct ft_strings *, unsigned min, char radix);
bool ft_strings_feed(struct ft_strings *, const unsigned char *data, size_t bytes, ft_write, void *context);
bool ft_strings_end(struct ft_strings *, ft_write, void *context);
#endif
