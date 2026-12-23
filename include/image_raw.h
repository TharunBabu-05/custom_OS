#ifndef OUROS_IMAGE_RAW_H
#define OUROS_IMAGE_RAW_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Raw pixel images: the only image format the kernel parses.
 * Layout: 8-byte magic "OURPIX01", little-endian u32 width and height, then
 * width*height little-endian 0xAARRGGBB pixels, row by row, nothing after.
 * PNG and BMP are decoded in user space (imgview -raw OUT FILE), so compressed
 * and variable-length formats never reach an EL1 parser. */
#define IMAGE_RAW_MAGIC "OURPIX01"
enum { IMAGE_RAW_HEADER = 16, IMAGE_RAW_DIMENSION_MAX = 4096, IMAGE_RAW_PIXELS_MAX = 4194304 };

static inline uint32_t image_raw_u32(const unsigned char *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Validate a header against the total file size. Fills width and height. */
static inline bool
image_raw_header(const unsigned char header[IMAGE_RAW_HEADER], uint64_t file_bytes, uint32_t *width, uint32_t *height)
{
    static const char magic[] = IMAGE_RAW_MAGIC;
    for (unsigned i = 0; i < 8; ++i) {
        if (header[i] != (unsigned char)magic[i]) { return false; }
    }
    uint32_t w = image_raw_u32(header + 8), h = image_raw_u32(header + 12);
    if (!w || !h || w > IMAGE_RAW_DIMENSION_MAX || h > IMAGE_RAW_DIMENSION_MAX ||
        (uint64_t)w * h > IMAGE_RAW_PIXELS_MAX || file_bytes != IMAGE_RAW_HEADER + (uint64_t)w * h * 4) {
        return false;
    }
    *width = w;
    *height = h;
    return true;
}

static inline void image_raw_put_header(unsigned char header[IMAGE_RAW_HEADER], uint32_t width, uint32_t height)
{
    static const char magic[] = IMAGE_RAW_MAGIC;
    for (unsigned i = 0; i < 8; ++i) { header[i] = (unsigned char)magic[i]; }
    for (unsigned i = 0; i < 4; ++i) {
        header[8 + i] = (unsigned char)(width >> (8 * i));
        header[12 + i] = (unsigned char)(height >> (8 * i));
    }
}
#endif
