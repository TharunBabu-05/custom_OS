/* Parametric CRCs (task 700): every named variant against its CRC
 * catalogue check value for "123456789"; Python's zlib.crc32 and
 * binascii.crc_hqx; values from an independent bit-at-a-time Python model
 * for 1,029 bytes, empty input and "a"; widths 3, 5, 7, 12 and 24 through
 * the parser; uneven pieces; and parser errors. */
#include "crc_model.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void expect(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}
static uint64_t once(const struct crc_model *m, const void *data, size_t n)
{
    struct crc c;
    if (!crc_init(&c, m)) { return ~(uint64_t)0; }
    crc_update(&c, data, n);
    return crc_final(&c);
}

/* Python: the catalogue parameters through a bit-at-a-time model, for
 * bytes(range(256)) * 4 + b"OurOS", b"" and b"a". */
static const struct {
    const char *name;
    uint64_t long_input, empty, a;
} PYTHON[] = {
    {"CRC-8/SMBUS", 0xe5, 0x0, 0x20},
    {"CRC-8/MAXIM-DOW", 0x1, 0x0, 0x3b},
    {"CRC-8/AUTOSAR", 0x13, 0x0, 0x7},
    {"CRC-8/BLUETOOTH", 0xfb, 0x0, 0x52},
    {"CRC-8/ROHC", 0x9d, 0xff, 0x16},
    {"CRC-16/ARC", 0x7b97, 0x0, 0xe8c1},
    {"CRC-16/IBM-3740", 0x7caa, 0xffff, 0x9d77},
    {"CRC-16/XMODEM", 0xb87c, 0x0, 0x7c87},
    {"CRC-16/KERMIT", 0xc601, 0x0, 0x728f},
    {"CRC-16/MODBUS", 0x9086, 0xffff, 0xa87e},
    {"CRC-16/IBM-SDLC", 0x52dd, 0x0, 0x82f7},
    {"CRC-16/USB", 0x6f79, 0x0, 0x5781},
    {"CRC-32/ISO-HDLC", 0xaa046d2e, 0x0, 0xe8b7be43},
    {"CRC-32/BZIP2", 0x4853bd71, 0x0, 0x19939b6b},
    {"CRC-32/ISCSI", 0xfe20b26b, 0x0, 0xc1d04330},
    {"CRC-32/CKSUM", 0x78915763, 0xffffffff, 0x579b24df},
    {"CRC-32/MPEG-2", 0xb7ac428e, 0xffffffff, 0xe66c6494},
    {"CRC-64/ECMA-182", 0x5991426f3ba99f9bu, 0x0, 0x548f120162451c62u},
    {"CRC-64/XZ", 0xff7b68e876730578u, 0x0, 0x330284772e652b05u},
    {"CRC-64/GO-ISO", 0x47a706132ed614cdu, 0x0, 0x3420000000000000u},
};

int main(void)
{
    static uint8_t data[1029];
    for (unsigned i = 0; i < 1024; ++i) { data[i] = (uint8_t)i; }
    memcpy(data + 1024, "OurOS", 5);
    char name[96];
    expect("20 named variants", crc_model_count() == 20 && !crc_model_at(20));
    for (size_t i = 0; i < crc_model_count(); ++i) {
        const struct crc_model *m = crc_model_at(i);
        snprintf(name, sizeof(name), "%s check value", m->name);
        expect(name, once(m, "123456789", 9) == m->check);
        snprintf(name, sizeof(name), "%s Python values", m->name);
        expect(
            name,
            !strcmp(m->name, PYTHON[i].name) && once(m, data, sizeof(data)) == PYTHON[i].long_input &&
                once(m, "", 0) == PYTHON[i].empty && once(m, "a", 1) == PYTHON[i].a);
        /* Fed in uneven pieces. */
        struct crc c;
        crc_init(&c, m);
        for (size_t at = 0, step = 1; at < sizeof(data); at += step, step = step * 3 % 41 + 1) {
            crc_update(&c, data + at, at + step <= sizeof(data) ? step : sizeof(data) - at);
        }
        snprintf(name, sizeof(name), "%s in pieces", m->name);
        expect(name, crc_final(&c) == PYTHON[i].long_input);
    }
    /* The catalogue check values themselves, as published. */
    static const struct {
        const char *name;
        uint64_t check;
    } CATALOGUE[] = {
        {"CRC-8/SMBUS", 0xf4},
        {"CRC-16/ARC", 0xbb3d},
        {"CRC-16/IBM-SDLC", 0x906e},
        {"CRC-32/ISO-HDLC", 0xcbf43926},
        {"CRC-32/ISCSI", 0xe3069283},
        {"CRC-64/XZ", 0x995dc9bbdf1939fau},
        {"CRC-64/GO-ISO", 0xb90956c775a41001u}};
    for (size_t i = 0; i < sizeof(CATALOGUE) / sizeof(CATALOGUE[0]); ++i) {
        const struct crc_model *m = crc_model_find(CATALOGUE[i].name);
        expect(CATALOGUE[i].name, m && m->check == CATALOGUE[i].check);
    }
    /* Python's zlib.crc32 and binascii.crc_hqx (XMODEM, and IBM-3740 with init 0xffff). */
    expect(
        "zlib.crc32",
        once(crc_model_find("crc-32"), data, sizeof(data)) == 0xaa046d2e &&
            once(crc_model_find("CRC-32"), "hello\n", 6) == 0x363a3020);
    expect(
        "binascii.crc_hqx",
        once(crc_model_find("CRC-16/XMODEM"), "123456789", 9) == 0x31c3 &&
            once(crc_model_find("CRC-16/CCITT-FALSE"), "123456789", 9) == 0x29b1);
    expect(
        "aliases",
        crc_model_find("CRC-32C") == crc_model_find("CRC-32/ISCSI") &&
            crc_model_find("crc-16/x-25") == crc_model_find("CRC-16/IBM-SDLC") &&
            crc_model_find("CRC-32/POSIX") == crc_model_find("CRC-32/CKSUM") &&
            crc_model_find("CRC-8/MAXIM") == crc_model_find("CRC-8/MAXIM-DOW"));
    expect("unknown name", !crc_model_find("CRC-32/NOPE") && !crc_model_find(""));
    /* Catalogue widths other than 8, 16, 32 and 64 through the parser. */
    static const struct {
        const char *spec;
        uint64_t check, long_input;
    } CUSTOM[] = {
        {"5,05,1f,1,1,1f", 0x19, 0x9}, /* CRC-5/USB */
        {"24,864cfb,b704ce,0,0,0", 0x21cf02, 0x99bbba}, /* CRC-24/OPENPGP */
        {"3,3,0,0,0,7", 0x4, UINT64_MAX}, /* CRC-3/GSM */
        {"7,0x9,0x0,0,0,0x0", 0x75, UINT64_MAX}, /* CRC-7/MMC */
        {"12,80f,0,0,1,0", 0xdaf, 0x8e1}, /* CRC-12/UMTS */
        {"64,42F0E1EBA9EA3693,FFFFFFFFFFFFFFFF,1,1,FFFFFFFFFFFFFFFF", 0x995dc9bbdf1939fau, 0xff7b68e876730578u}};
    for (size_t i = 0; i < sizeof(CUSTOM) / sizeof(CUSTOM[0]); ++i) {
        struct crc_model m;
        snprintf(name, sizeof(name), "custom %s", CUSTOM[i].spec);
        expect(
            name,
            crc_model_parse(CUSTOM[i].spec, strlen(CUSTOM[i].spec), &m) && m.check == CUSTOM[i].check &&
                !strcmp(m.name, "custom") &&
                (CUSTOM[i].long_input == UINT64_MAX || once(&m, data, sizeof(data)) == CUSTOM[i].long_input));
    }
    const char *bad[] = {
        "",
        "0,1,0,0,0,0",
        "65,1,0,0,0,0",
        "8,100,0,0,0,0",
        "8,7,0,2,0,0",
        "8,7,0,0,0",
        "8,7,0,0,0,0,",
        "8,7,0,0,0,0,0",
        "8,g,0,0,0,0",
        "8,,0,0,0,0",
        "x,7,0,0,0,0",
        "8,7,1ff,0,0,0",
        "8,7,0,0,0,10000000000000000",
        "8,0x,0,0,0,0"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        struct crc_model m;
        snprintf(name, sizeof(name), "parse refuses \"%s\"", bad[i]);
        expect(name, !crc_model_parse(bad[i], strlen(bad[i]), &m));
    }
    struct crc c;
    struct crc_model wide = {"wide", 8, 0x107, 0, 0, 0, false, false};
    expect("init refuses a polynomial wider than the width", !crc_init(&c, &wide));
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u CRC cases (catalogue check values, zlib and binascii, Python model, widths 3 to 64).\n", total);
    return 0;
}
