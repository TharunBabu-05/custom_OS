#ifndef OUROS_LIFE_H
#define OUROS_LIFE_H
/* ulife (task 671): Life-like cellular automata with any B/S rule, RLE
 * patterns, and wrapping (torus) or bounded boards up to 256 x 256. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { LIFE_MAX = 256 };
struct life {
    unsigned width, height;
    bool wrap;
    uint16_t birth, survive; /* bit n: n live neighbours */
    uint8_t cells[LIFE_MAX * LIFE_MAX], next[LIFE_MAX * LIFE_MAX];
};
/* "B3/S23" (case-insensitive, either order); false when malformed. */
bool life_rule(struct life *, const char *rule);
void life_init(struct life *, unsigned width, unsigned height, bool wrap);
bool life_get(const struct life *, unsigned x, unsigned y);
void life_set(struct life *, unsigned x, unsigned y, bool alive);
void life_step(struct life *);
unsigned life_population(const struct life *);
/* Places an RLE pattern ("x = 3, y = 3, rule = B3/S23" then b/o/$ runs
 * ending in '!') with its top-left at (x, y); a rule in the header is
 * applied. False when malformed or outside the board. */
bool life_load_rle(struct life *, const char *text, size_t bytes, unsigned x, unsigned y);
#endif
