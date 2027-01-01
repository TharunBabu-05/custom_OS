#ifndef OUROS_PNG_WRITE_H
#define OUROS_PNG_WRITE_H
/* PNG writing (task 673): 8-bit RGBA (colour type 6), one IDAT chunk of
 * zlib data made from lib/compress.c's DEFLATE, and CRC-32 per chunk.
 * Pixels are 0xAARRGGBB, as lib/image_decode.c produces them. */
#include <stddef.h>
#include <stdint.h>

/* The scratch bytes png_write needs for an image of this size. */
size_t png_write_scratch(uint32_t width, uint32_t height);
/* Returns the PNG's size, or 0 when out or scratch is too small. */
size_t png_write(
    const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity,
    unsigned char *scratch, size_t scratch_bytes);
#endif
