/* uimg (task 673): images of up to 512 x 512 pixels in PNG, PPM, PGM, PBM
 * or BMP, chosen by magic bytes on input and by extension on output.
 *   uimg info IN
 *   uimg convert IN OUT
 *   uimg scale WIDTH HEIGHT [-b] IN OUT   (nearest, or bilinear with -b)
 *   uimg crop X Y WIDTH HEIGHT IN OUT */
#include "image_decode.h"
#include "image_pnm.h"
#include "libc.h"
#include "png_write.h"
#include "text_io.h"

enum { SIDE_MAX = 512, PIXELS = SIDE_MAX * SIDE_MAX, FILE_MAX = 4 << 20 };

/* Anonymous memory, with every page touched: the kernel copies into pages
 * that are already mapped writable. */
static void *memory(size_t bytes)
{
    int64_t at = uos_mmap(0, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (at < 0) { return NULL; }
    unsigned char *p = (unsigned char *)(uintptr_t)at;
    for (size_t i = 0; i < bytes; i += 4096) { p[i] = 0; }
    return p;
}

static unsigned char *file;
static uint32_t *image, *result;

static bool load(const char *path, uint32_t *width, uint32_t *height)
{
    int64_t handle = uos_open(path, UOS_READ);
    if (handle < 0) {
        printf("uimg: %s: cannot open\n", path);
        return false;
    }
    size_t used = 0;
    for (int64_t n; used < FILE_MAX && (n = uos_read((uint64_t)handle, file + used, TEXT_IO_BYTES)) > 0;) {
        used += (size_t)n;
    }
    (void)uos_close((uint64_t)handle);
    bool ok;
    struct image_info info;
    if (used >= 8 && file[0] == 0x89 && file[1] == 'P') {
        ok = image_probe(file, used, &info) && info.width <= SIDE_MAX && info.height <= SIDE_MAX;
        void *work = ok ? memory(info.scratch + 4096) : NULL;
        ok = work && image_decode(file, used, image, PIXELS, work, info.scratch);
        *width = info.width;
        *height = info.height;
    } else if (used >= 2 && file[0] == 'B' && file[1] == 'M') {
        ok = bmp_read(file, used, image, PIXELS, width, height);
    } else {
        ok = pnm_read(file, used, image, PIXELS, width, height);
    }
    if (!ok) { printf("uimg: %s: unsupported, malformed or larger than %d x %d\n", path, SIDE_MAX, SIDE_MAX); }
    return ok;
}

static bool ends_with(const char *s, const char *suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    if (n < m) { return false; }
    for (size_t i = 0; i < m; ++i) {
        if (tolower(s[n - m + i]) != suffix[i]) { return false; }
    }
    return true;
}

static bool save(const char *path, const uint32_t *pixels, uint32_t width, uint32_t height)
{
    size_t n;
    if (ends_with(path, ".png")) {
        size_t scratch_bytes = png_write_scratch(width, height);
        unsigned char *scratch = memory(scratch_bytes);
        n = scratch ? png_write(pixels, width, height, file, FILE_MAX, scratch, scratch_bytes) : 0;
    } else if (ends_with(path, ".bmp")) {
        n = bmp_write(pixels, width, height, file, FILE_MAX);
    } else {
        char kind = ends_with(path, ".ppm") ? '6' : ends_with(path, ".pgm") ? '5' : ends_with(path, ".pbm") ? '4' : 0;
        if (!kind) {
            printf("uimg: %s: use .png, .ppm, .pgm, .pbm or .bmp\n", path);
            return false;
        }
        n = pnm_write(kind, pixels, width, height, file, FILE_MAX);
    }
    int64_t handle = n ? uos_open(path, UOS_WRITE | UOS_CREATE | UOS_TRUNC) : -1;
    bool ok = handle >= 0;
    for (size_t at = 0; ok && at < n;) {
        int64_t w = uos_write_file((uint64_t)handle, file + at, n - at);
        ok = w > 0;
        at += ok ? (size_t)w : 0;
    }
    if (handle >= 0 && uos_close((uint64_t)handle)) { ok = false; }
    if (!ok) { printf("uimg: %s: cannot write\n", path); }
    return ok;
}

static uint32_t channel(uint32_t px, int shift) { return px >> shift & 255; }

/* Bilinear in 16.16 fixed point; nearest picks the source pixel under the centre. */
static void scale(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, bool bilinear)
{
    for (uint32_t y = 0; y < dh; ++y) {
        for (uint32_t x = 0; x < dw; ++x) {
            int64_t fx = (((int64_t)x * 2 + 1) * sw * 65536) / (2 * dw) - 32768;
            int64_t fy = (((int64_t)y * 2 + 1) * sh * 65536) / (2 * dh) - 32768;
            if (fx < 0) { fx = 0; }
            if (fy < 0) { fy = 0; }
            uint32_t x0 = (uint32_t)(fx >> 16), y0 = (uint32_t)(fy >> 16);
            if (x0 >= sw) { x0 = sw - 1; }
            if (y0 >= sh) { y0 = sh - 1; }
            if (!bilinear) {
                uint32_t nx = (uint32_t)((((int64_t)x * 2 + 1) * sw) / (2 * dw)),
                         ny = (uint32_t)((((int64_t)y * 2 + 1) * sh) / (2 * dh));
                result[y * dw + x] = image[(ny < sh ? ny : sh - 1) * sw + (nx < sw ? nx : sw - 1)];
                continue;
            }
            uint32_t x1 = x0 + 1 < sw ? x0 + 1 : x0, y1 = y0 + 1 < sh ? y0 + 1 : y0;
            uint32_t ax = (uint32_t)(fx & 0xffff), ay = (uint32_t)(fy & 0xffff), px = 0;
            for (int shift = 0; shift < 32; shift += 8) {
                uint64_t top = channel(image[y0 * sw + x0], shift) * (uint64_t)(65536 - ax) +
                    channel(image[y0 * sw + x1], shift) * (uint64_t)ax;
                uint64_t bottom = channel(image[y1 * sw + x0], shift) * (uint64_t)(65536 - ax) +
                    channel(image[y1 * sw + x1], shift) * (uint64_t)ax;
                uint64_t v = (top * (65536 - ay) + bottom * ay + (UINT64_C(1) << 31)) >> 32;
                px |= (uint32_t)v << shift;
            }
            result[y * dw + x] = px;
        }
    }
}

static int usage(void)
{
    uos_puts("Usage: uimg info IN | convert IN OUT | scale W H [-b] IN OUT | crop X Y W H IN OUT\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char command[16], args[6][256];
    if (argc < 3 || uos_arg(1, command, sizeof(command)) <= 0) { return usage(); }
    for (unsigned i = 2; i < argc && i < 8; ++i) {
        if (uos_arg(i, args[i - 2], sizeof(args[0])) < 0) { return usage(); }
    }
    file = memory(FILE_MAX);
    image = memory(PIXELS * 4);
    result = memory(PIXELS * 4);
    if (!file || !image || !result) {
        uos_puts("uimg: out of memory\n");
        return 1;
    }
    uint32_t w, h;
    if (!strcmp(command, "info") && argc == 3) {
        if (!load(args[0], &w, &h)) { return 1; }
        printf("%u x %u\n", w, h);
        return 0;
    }
    if (!strcmp(command, "convert") && argc == 4) {
        return load(args[0], &w, &h) && save(args[1], image, w, h) ? 0 : 1;
    }
    unsigned values[4];
    if (!strcmp(command, "scale") && (argc == 6 || argc == 7)) {
        bool bilinear = argc == 7 && !strcmp(args[2], "-b");
        if ((argc == 7 && !bilinear) || !app_args_uint(args[0], SIDE_MAX, &values[0]) ||
            !app_args_uint(args[1], SIDE_MAX, &values[1]) || !values[0] || !values[1]) {
            return usage();
        }
        const char *in = args[bilinear ? 3 : 2], *out = args[bilinear ? 4 : 3];
        if (!load(in, &w, &h)) { return 1; }
        scale(w, h, values[0], values[1], bilinear);
        return save(out, result, values[0], values[1]) ? 0 : 1;
    }
    if (!strcmp(command, "crop") && argc == 8) {
        for (int i = 0; i < 4; ++i) {
            if (!app_args_uint(args[i], SIDE_MAX, &values[i])) { return usage(); }
        }
        if (!load(args[4], &w, &h)) { return 1; }
        if (!values[2] || !values[3] || values[0] + values[2] > w || values[1] + values[3] > h) {
            uos_puts("uimg: crop rectangle outside the image\n");
            return 1;
        }
        for (unsigned y = 0; y < values[3]; ++y) {
            for (unsigned x = 0; x < values[2]; ++x) {
                result[y * values[2] + x] = image[(values[1] + y) * w + values[0] + x];
            }
        }
        return save(args[5], result, values[2], values[3]) ? 0 : 1;
    }
    return usage();
}
