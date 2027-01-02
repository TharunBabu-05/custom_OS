/* Netpbm and BMP (task 674): exact round trips and hand-made files. */
#include "image_pnm.h"
#include <stdio.h>
#include <string.h>

static uint32_t image[64], back[64];
static unsigned char file[4096];
static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

int main(void)
{
    /* A 5x3 colour image with an odd width (BMP row padding, PBM bit packing). */
    for (int i = 0; i < 15; ++i) {
        image[i] = 0xff000000u | (uint32_t)(i * 17) << 16 | (uint32_t)(255 - i * 9) << 8 | (uint32_t)(i * 5);
    }
    uint32_t w, h;
    for (char kind = '3'; kind <= '6'; kind += 3) {
        size_t n = pnm_write(kind, image, 5, 3, file, sizeof(file));
        check(
            kind == '3' ? "P3 round trip" : "P6 round trip",
            n && pnm_read(file, n, back, 64, &w, &h) && w == 5 && h == 3 && !memcmp(image, back, 15 * 4));
    }
    size_t n = bmp_write(image, 5, 3, file, sizeof(file));
    check(
        "BMP round trip",
        n == 54 + 16 * 3 && bmp_read(file, n, back, 64, &w, &h) && w == 5 && h == 3 && !memcmp(image, back, 15 * 4));
    /* Grey and bitmap formats keep grey and black-and-white images exactly. */
    for (int i = 0; i < 15; ++i) { image[i] = 0xff000000u | (uint32_t)(i * 17) * 0x010101u; }
    for (char kind = '2'; kind <= '5'; kind += 3) {
        n = pnm_write(kind, image, 5, 3, file, sizeof(file));
        check("PGM round trip", n && pnm_read(file, n, back, 64, &w, &h) && !memcmp(image, back, 15 * 4));
    }
    for (int i = 0; i < 15; ++i) { image[i] = i % 3 ? 0xffffffffu : 0xff000000u; }
    for (char kind = '1'; kind <= '4'; kind += 3) {
        n = pnm_write(kind, image, 5, 3, file, sizeof(file));
        check("PBM round trip", n && pnm_read(file, n, back, 64, &w, &h) && !memcmp(image, back, 15 * 4));
    }
    /* Hand-made files: comments, a small maxval, 16-bit samples, a top-down BMP. */
    const char *p1 = "P1\n# a comment\n2 2\n1 0\n0 1\n";
    check(
        "P1",
        pnm_read((const unsigned char *)p1, strlen(p1), back, 64, &w, &h) && back[0] == 0xff000000u &&
            back[1] == 0xffffffffu && back[3] == 0xff000000u);
    const char *p2 = "P2 2 1 15 15 0";
    check(
        "P2 maxval 15",
        pnm_read((const unsigned char *)p2, strlen(p2), back, 64, &w, &h) && back[0] == 0xffffffffu &&
            back[1] == 0xff000000u);
    const unsigned char p5[] = {'P', '5', ' ', '1', ' ', '1', ' ', '6', '5', '5', '3', '5', '\n', 0x80, 0x00};
    check("P5 16-bit", pnm_read(p5, sizeof(p5), back, 64, &w, &h) && back[0] == 0xff808080u);
    check("P6 short data", !pnm_read((const unsigned char *)"P6 2 2 255\nabc", 14, back, 64, &w, &h));
    check("P3 sample above maxval", !pnm_read((const unsigned char *)"P3 1 1 100 200 0 0", 18, back, 64, &w, &h));
    check("too large", !pnm_read((const unsigned char *)"P6 100 100 255\n", 15, back, 64, &w, &h));
    n = bmp_write(image, 5, 3, file, sizeof(file));
    int32_t negative = -3;
    memcpy(file + 22, &negative, 4);
    check("BMP top-down", bmp_read(file, n, back, 64, &w, &h) && back[0] == image[10] && back[10] == image[0]);
    check("BMP truncated", !bmp_read(file, n - 1, back, 64, &w, &h));
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u Netpbm and BMP cases (round trips of all seven formats, hand-made files, errors).\n", total);
    return 0;
}
