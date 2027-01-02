/* Rocksoft-model CRCs with a 256-entry table (task 700). A reflected CRC
 * keeps its register in the low bits and shifts right; a normal one keeps
 * it in the top bits of 64 and shifts left, so every width from 1 to 64
 * uses the same byte step. */
#include "crc_model.h"

#define ONES (~(uint64_t)0)
/* The CRC catalogue (reveng.sourceforge.io/crc-catalogue) entries. */
static const struct crc_model MODELS[] = {
    {"CRC-8/SMBUS", 8, 0x07, 0x00, 0x00, 0xf4, false, false},
    {"CRC-8/MAXIM-DOW", 8, 0x31, 0x00, 0x00, 0xa1, true, true},
    {"CRC-8/AUTOSAR", 8, 0x2f, 0xff, 0xff, 0xdf, false, false},
    {"CRC-8/BLUETOOTH", 8, 0xa7, 0x00, 0x00, 0x26, true, true},
    {"CRC-8/ROHC", 8, 0x07, 0xff, 0x00, 0xd0, true, true},
    {"CRC-16/ARC", 16, 0x8005, 0x0000, 0x0000, 0xbb3d, true, true},
    {"CRC-16/IBM-3740", 16, 0x1021, 0xffff, 0x0000, 0x29b1, false, false},
    {"CRC-16/XMODEM", 16, 0x1021, 0x0000, 0x0000, 0x31c3, false, false},
    {"CRC-16/KERMIT", 16, 0x1021, 0x0000, 0x0000, 0x2189, true, true},
    {"CRC-16/MODBUS", 16, 0x8005, 0xffff, 0x0000, 0x4b37, true, true},
    {"CRC-16/IBM-SDLC", 16, 0x1021, 0xffff, 0xffff, 0x906e, true, true},
    {"CRC-16/USB", 16, 0x8005, 0xffff, 0xffff, 0xb4c8, true, true},
    {"CRC-32/ISO-HDLC", 32, 0x04c11db7, 0xffffffff, 0xffffffff, 0xcbf43926, true, true},
    {"CRC-32/BZIP2", 32, 0x04c11db7, 0xffffffff, 0xffffffff, 0xfc891918, false, false},
    {"CRC-32/ISCSI", 32, 0x1edc6f41, 0xffffffff, 0xffffffff, 0xe3069283, true, true},
    {"CRC-32/CKSUM", 32, 0x04c11db7, 0x00000000, 0xffffffff, 0x765e7680, false, false},
    {"CRC-32/MPEG-2", 32, 0x04c11db7, 0xffffffff, 0x00000000, 0x0376e6e7, false, false},
    {"CRC-64/ECMA-182", 64, 0x42f0e1eba9ea3693, 0, 0, 0x6c40df5f0b497347, false, false},
    {"CRC-64/XZ", 64, 0x42f0e1eba9ea3693, ONES, ONES, 0x995dc9bbdf1939fa, true, true},
    {"CRC-64/GO-ISO", 64, 0x1b, ONES, ONES, 0xb90956c775a41001, true, true},
};
/* Catalogue aliases of the entries above. */
static const struct {
    const char *alias, *name;
} ALIASES[] = {
    {"CRC-8", "CRC-8/SMBUS"},
    {"CRC-8/MAXIM", "CRC-8/MAXIM-DOW"},
    {"DOW-CRC", "CRC-8/MAXIM-DOW"},
    {"CRC-16", "CRC-16/ARC"},
    {"CRC-16/LHA", "CRC-16/ARC"},
    {"CRC-IBM", "CRC-16/ARC"},
    {"CRC-16/CCITT-FALSE", "CRC-16/IBM-3740"},
    {"CRC-16/AUTOSAR", "CRC-16/IBM-3740"},
    {"CRC-16/ACORN", "CRC-16/XMODEM"},
    {"CRC-16/LTE", "CRC-16/XMODEM"},
    {"CRC-16/V-41-MSB", "CRC-16/XMODEM"},
    {"XMODEM", "CRC-16/XMODEM"},
    {"ZMODEM", "CRC-16/XMODEM"},
    {"CRC-16/CCITT", "CRC-16/KERMIT"},
    {"CRC-16/CCITT-TRUE", "CRC-16/KERMIT"},
    {"CRC-16/V-41-LSB", "CRC-16/KERMIT"},
    {"KERMIT", "CRC-16/KERMIT"},
    {"MODBUS", "CRC-16/MODBUS"},
    {"CRC-16/ISO-HDLC", "CRC-16/IBM-SDLC"},
    {"CRC-16/X-25", "CRC-16/IBM-SDLC"},
    {"CRC-B", "CRC-16/IBM-SDLC"},
    {"X-25", "CRC-16/IBM-SDLC"},
    {"CRC-32", "CRC-32/ISO-HDLC"},
    {"CRC-32/ADCCP", "CRC-32/ISO-HDLC"},
    {"CRC-32/V-42", "CRC-32/ISO-HDLC"},
    {"CRC-32/XZ", "CRC-32/ISO-HDLC"},
    {"PKZIP", "CRC-32/ISO-HDLC"},
    {"CRC-32/AAL5", "CRC-32/BZIP2"},
    {"CRC-32/DECT-B", "CRC-32/BZIP2"},
    {"B-CRC-32", "CRC-32/BZIP2"},
    {"CRC-32C", "CRC-32/ISCSI"},
    {"CRC-32/BASE91-C", "CRC-32/ISCSI"},
    {"CRC-32/CASTAGNOLI", "CRC-32/ISCSI"},
    {"CRC-32/INTERLAKEN", "CRC-32/ISCSI"},
    {"CKSUM", "CRC-32/CKSUM"},
    {"CRC-32/POSIX", "CRC-32/CKSUM"},
    {"CRC-64", "CRC-64/ECMA-182"},
    {"CRC-64/GO-ECMA", "CRC-64/XZ"},
};

size_t crc_model_count(void) { return sizeof(MODELS) / sizeof(MODELS[0]); }

const struct crc_model *crc_model_at(size_t index) { return index < crc_model_count() ? &MODELS[index] : NULL; }

static bool same_name(const char *a, const char *b)
{
    for (;; ++a, ++b) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a, y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y) { return false; }
        if (!x) { return true; }
    }
}

const struct crc_model *crc_model_find(const char *name)
{
    if (!name) { return NULL; }
    for (size_t i = 0; i < sizeof(ALIASES) / sizeof(ALIASES[0]); ++i) {
        if (same_name(name, ALIASES[i].alias)) { name = ALIASES[i].name; }
    }
    for (size_t i = 0; i < crc_model_count(); ++i) {
        if (same_name(name, MODELS[i].name)) { return &MODELS[i]; }
    }
    return NULL;
}

static uint64_t reflect(uint64_t v, unsigned width)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < width; ++i, v >>= 1) { r = r << 1 | (v & 1); }
    return r;
}

static uint64_t mask(unsigned width) { return width == 64 ? ONES : ((uint64_t)1 << width) - 1; }

bool crc_init(struct crc *c, const struct crc_model *m)
{
    if (!c || !m || !m->width || m->width > 64 || (m->poly | m->init | m->xorout) & ~mask(m->width)) { return false; }
    unsigned w = m->width;
    c->width = w;
    c->refin = m->refin;
    c->refout = m->refout;
    c->xorout = m->xorout;
    if (m->refin) {
        uint64_t poly = reflect(m->poly, w);
        for (unsigned i = 0; i < 256; ++i) {
            uint64_t r = i;
            for (unsigned k = 0; k < 8; ++k) { r = r & 1 ? r >> 1 ^ poly : r >> 1; }
            c->table[i] = r;
        }
        c->reg = reflect(m->init, w);
    } else {
        uint64_t poly = m->poly << (64 - w);
        for (unsigned i = 0; i < 256; ++i) {
            uint64_t r = (uint64_t)i << 56;
            for (unsigned k = 0; k < 8; ++k) { r = r >> 63 ? r << 1 ^ poly : r << 1; }
            c->table[i] = r;
        }
        c->reg = m->init << (64 - w);
    }
    return true;
}

void crc_update(struct crc *c, const void *data, size_t bytes)
{
    const uint8_t *p = data;
    uint64_t r = c->reg;
    if (c->refin) {
        while (bytes--) { r = r >> 8 ^ c->table[(r ^ *p++) & 0xff]; }
    } else {
        while (bytes--) { r = r << 8 ^ c->table[(r >> 56 ^ *p++) & 0xff]; }
    }
    c->reg = r;
}

uint64_t crc_final(const struct crc *c)
{
    /* The register holds the CRC reflected when refin is set. */
    uint64_t r = c->refin ? c->reg : c->reg >> (64 - c->width);
    if (c->refin != c->refout) { r = reflect(r, c->width); }
    return (r ^ c->xorout) & mask(c->width);
}

/* One hexadecimal field of at most 16 digits, with an optional 0x. */
static bool field(const char **p, const char *end, bool decimal, uint64_t *value)
{
    const char *s = *p;
    if (!decimal && end - s >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; }
    unsigned count = 0;
    uint64_t v = 0;
    for (; s < end && *s != ','; ++s, ++count) {
        char c = *s;
        unsigned d = c >= '0' && c <= '9'      ? (unsigned)(c - '0')
            : !decimal && c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
            : !decimal && c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10)
                                               : 99;
        if (d == 99 || count == (decimal ? 2u : 16u)) { return false; }
        v = v * (decimal ? 10 : 16) + d;
    }
    if (!count) { return false; }
    *p = s;
    *value = v;
    return true;
}

bool crc_model_parse(const char *text, size_t bytes, struct crc_model *out)
{
    if (!text || !out) { return false; }
    const char *p = text, *end = text + bytes;
    uint64_t v[6];
    for (unsigned i = 0; i < 6; ++i) {
        if (i && (p == end || *p++ != ',')) { return false; }
        if (!field(&p, end, i == 0 || i == 3 || i == 4, &v[i])) { return false; }
    }
    if (p != end || v[3] > 1 || v[4] > 1) { return false; }
    struct crc_model m = {"custom", (unsigned)v[0], v[1], v[2], v[5], 0, v[3] != 0, v[4] != 0};
    struct crc c;
    if (!crc_init(&c, &m)) { return false; }
    crc_update(&c, "123456789", 9);
    m.check = crc_final(&c);
    *out = m;
    return true;
}
