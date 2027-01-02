/* xxd (task 676): output in xxd's layout and dump/reverse round trips. */
#include "xxd_engine.h"
#include <stdio.h>
#include <string.h>

static unsigned char output[8192];
static size_t used;
static bool collect(void *context, const void *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}
static unsigned failed, total;
static void expect(const char *name, const char *want)
{
    ++total;
    if (strcmp((const char *)output, want)) {
        printf("FAIL %s:\n[%s]\n", name, output);
        ++failed;
    }
    used = 0;
    output[0] = 0;
}
static void dump(enum xx_style style, unsigned columns, unsigned group, const char *name, const void *data, size_t n)
{
    struct xx_dump d;
    xx_dump_init(&d, style, columns, group, false, 0, name);
    (void)(xx_dump_feed(&d, data, n, collect, NULL) && xx_dump_end(&d, collect, NULL));
}

int main(void)
{
    dump(XX_DUMP, 0, 2, NULL, "hello\n", 6);
    expect("dump", "00000000: 6865 6c6c 6f0a                           hello.\n");
    dump(XX_DUMP, 0, 2, NULL, "0123456789abcdefXY", 18);
    expect(
        "two lines",
        "00000000: 3031 3233 3435 3637 3839 6162 6364 6566  0123456789abcdef\n"
        "00000010: 5859                                     XY\n");
    dump(XX_DUMP, 8, 4, NULL, "abcdefgh", 8);
    expect("-c 8 -g 4", "00000000: 61626364 65666768  abcdefgh\n");
    dump(XX_PLAIN, 0, 0, NULL, "hi\xff", 3);
    expect("-p", "6869ff\n");
    dump(XX_INCLUDE, 0, 0, "a.bin", "\x01\x02\x03", 3);
    expect("-i", "unsigned char a_bin[] = {\n  0x01, 0x02, 0x03\n};\nunsigned int a_bin_len = 3;\n");
    dump(XX_INCLUDE, 2, 0, "x", "abcd", 4);
    expect("-i full lines", "unsigned char x[] = {\n  0x61, 0x62,\n  0x63, 0x64\n};\nunsigned int x_len = 4;\n");
    /* Round trips through the dump and the reverse, in both styles. */
    unsigned char data[700];
    for (int i = 0; i < 700; ++i) { data[i] = (unsigned char)(i * 37 + 11); }
    static char text[8192];
    for (int style = 0; style < 2; ++style) {
        dump(style ? XX_PLAIN : XX_DUMP, 0, 2, NULL, data, sizeof(data));
        memcpy(text, output, used + 1);
        size_t text_bytes = used;
        used = 0;
        struct xx_reverse r;
        xx_reverse_init(&r, style == 1);
        bool ok = xx_reverse_feed(&r, text, 100, collect, NULL) &&
            xx_reverse_feed(&r, text + 100, text_bytes - 100, collect, NULL) && xx_reverse_end(&r, collect, NULL);
        ++total;
        if (!ok || used != sizeof(data) || memcmp(output, data, sizeof(data))) {
            printf("FAIL round trip %d: %zu bytes\n", style, used);
            ++failed;
        }
        used = 0;
    }
    /* A dump that starts later is padded with zeros. */
    struct xx_reverse r;
    xx_reverse_init(&r, false);
    const char *late = "00000004: 4142  AB\n";
    ++total;
    if (!xx_reverse_feed(&r, late, strlen(late), collect, NULL) || used != 6 || memcmp(output, "\0\0\0\0AB", 6)) {
        printf("FAIL offset padding\n");
        ++failed;
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u xxd cases (layout, -c, -g, -p, -i, reverse round trips, offsets).\n", total);
    return 0;
}
