#ifndef OUROS_XXD_ENGINE_H
#define OUROS_XXD_ENGINE_H
/* xxd (task 676): hex dumps in xxd's layout, plain (-p) and C include (-i)
 * output, and the reverse (-r) that turns a dump back into bytes. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*xx_write)(void *context, const void *data, size_t bytes);
enum xx_style { XX_DUMP, XX_PLAIN, XX_INCLUDE };
struct xx_dump {
    enum xx_style style;
    unsigned columns, group;
    bool upper;
    uint64_t offset;
    unsigned char line[256];
    size_t used;
    uint64_t total;
    char name[64]; /* the C identifier of -i; empty for standard input */
};
/* columns 0 means the default (16, 30 plain, 12 include); group 0 means none. */
void xx_dump_init(
    struct xx_dump *, enum xx_style, unsigned columns, unsigned group, bool upper, uint64_t offset,
    const char *file_name);
bool xx_dump_feed(struct xx_dump *, const unsigned char *data, size_t bytes, xx_write, void *context);
bool xx_dump_end(struct xx_dump *, xx_write, void *context);

/* Reverse: each dump line is "OFFSET: HEX ... ASCII"; with plain, all hex
 * digits count. Bytes go out in order, a jump forward filled with zeros. */
enum { XX_GAP_MAX = 16 << 20 };
struct xx_reverse {
    bool plain, half;
    bool too_far; /* a line's offset jumped more than XX_GAP_MAX ahead or back: it was skipped */
    unsigned char nibble;
    uint64_t position;
    char line[512];
    size_t used;
};
void xx_reverse_init(struct xx_reverse *, bool plain);
bool xx_reverse_feed(struct xx_reverse *, const char *text, size_t bytes, xx_write, void *context);
bool xx_reverse_end(struct xx_reverse *, xx_write, void *context);
#endif
