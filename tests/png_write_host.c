/* PNG writing (task 673): the in-tree decoder reads back what the writer
 * wrote, pixel for pixel; scripts/test-png-write.ps1 also checks the file
 * with Python's zlib. */
#include "compress.h"
#include "image_decode.h"
#include "png_write.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    enum { W = 37, H = 23 };
    static uint32_t pixels[W * H], back[W * H];
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            pixels[y * W + x] =
                (uint32_t)(255 - x) << 24 | (uint32_t)(x * 7) << 16 | (uint32_t)(y * 11) << 8 | (uint32_t)((x ^ y) * 3);
        }
    }
    static unsigned char out[65536], scratch[65536];
    size_t n = png_write(pixels, W, H, out, sizeof(out), scratch, sizeof(scratch));
    struct image_info info;
    unsigned failed = 0;
    if (!n || !image_probe(out, n, &info) || info.width != W || info.height != H) {
        printf("FAIL probe\n");
        return 1;
    }
    void *work = malloc(info.scratch);
    if (!image_decode(out, n, back, W * H, work, info.scratch) || memcmp(pixels, back, sizeof(pixels))) {
        printf("FAIL decode differs\n");
        ++failed;
    }
    free(work);
    if (png_write(pixels, W, H, out, 100, scratch, sizeof(scratch)) ||
        png_write(pixels, W, H, out, sizeof(out), scratch, 10)) {
        printf("FAIL small buffers accepted\n");
        ++failed;
    }
    if (argc == 2) {
        n = png_write(pixels, W, H, out, sizeof(out), scratch, sizeof(scratch));
        FILE *f = fopen(argv[1], "wb");
        if (!f || fwrite(out, 1, n, f) != n || fclose(f)) { return 2; }
    }
    if (failed) { return 1; }
    printf("PASS: a %dx%d RGBA PNG decodes back to the same pixels; short buffers are refused.\n", W, H);
    return 0;
}
