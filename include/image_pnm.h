#ifndef OUROS_IMAGE_PNM_H
#define OUROS_IMAGE_PNM_H
/* Netpbm (PBM, PGM, PPM; plain P1-P3 and raw P4-P6) and uncompressed BMP
 * (24 and 32 bit, bottom-up or top-down) readers and writers (task 674).
 * Pixels are 0xAARRGGBB, as lib/image_decode.c produces them. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decodes into pixels (capacity in pixels). Samples above 255 (maxval up
 * to 65535) are scaled to 8 bits. False for malformed or oversized input. */
bool pnm_read(
    const unsigned char *data, size_t bytes, uint32_t *pixels, size_t capacity, uint32_t *width, uint32_t *height);
/* Writes kind '1'-'6' (P1-P6): PBM thresholds luminance at 128 (1 = black),
 * PGM stores luminance. Returns the bytes written, or 0 if out is too small. */
size_t
pnm_write(char kind, const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity);
bool bmp_read(
    const unsigned char *data, size_t bytes, uint32_t *pixels, size_t capacity, uint32_t *width, uint32_t *height);
/* A 24-bit bottom-up BI_RGB bitmap. */
size_t bmp_write(const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity);
#endif
