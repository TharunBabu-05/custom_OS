/* cksum and sum algorithms (task 663); see checksums.h. */
#include "checksums.h"

static uint32_t table[256];

static void build_table(void)
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; ++k) { c = c & 0x80000000u ? c << 1 ^ 0x04c11db7u : c << 1; }
        table[i] = c;
    }
}

void ck_init(struct ck_state *s)
{
    if (!table[1]) { build_table(); }
    *s = (struct ck_state){0};
}

void ck_update(struct ck_state *s, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes; ++i) {
        s->crc = s->crc << 8 ^ table[(s->crc >> 24 ^ p[i]) & 0xff];
        s->bsd = ((s->bsd >> 1) + ((s->bsd & 1) << 15) + p[i]) & 0xffff;
        s->sysv += p[i];
    }
    s->length += bytes;
}

uint32_t ck_posix(const struct ck_state *s)
{
    uint32_t crc = s->crc;
    for (uint64_t n = s->length; n; n >>= 8) { crc = crc << 8 ^ table[(crc >> 24 ^ (uint32_t)(n & 0xff)) & 0xff]; }
    return ~crc;
}

unsigned ck_bsd(const struct ck_state *s) { return s->bsd; }

unsigned ck_sysv(const struct ck_state *s)
{
    uint32_t r = (s->sysv & 0xffff) + (s->sysv >> 16);
    return (r & 0xffff) + (r >> 16);
}
