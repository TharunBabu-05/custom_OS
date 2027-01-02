#ifndef OUROS_CRC_MODEL_H
#define OUROS_CRC_MODEL_H
/* Parametric CRCs in the Rocksoft model (Williams, "A painless guide to CRC
 * error detection algorithms"), widths 1 to 64, with 20 named variants
 * from the CRC catalogue (task 700). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct crc_model {
    const char *name;
    unsigned width;
    uint64_t poly, init, xorout, check;
    bool refin, refout;
};
struct crc {
    uint64_t table[256], reg, xorout;
    unsigned width;
    bool refin, refout;
};
size_t crc_model_count(void);
const struct crc_model *crc_model_at(size_t index);
/* A catalogue name or alias, compared without case; NULL if unknown. */
const struct crc_model *crc_model_find(const char *name);
/* "WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT": width in decimal, the rest in hex
 * (an optional 0x), REFIN and REFOUT 0 or 1. The name is "custom" and the
 * check value is computed. */
bool crc_model_parse(const char *text, size_t bytes, struct crc_model *out);
/* False when the width is outside 1..64 or a value is wider than it. */
bool crc_init(struct crc *, const struct crc_model *);
void crc_update(struct crc *, const void *data, size_t bytes);
uint64_t crc_final(const struct crc *);
#endif
