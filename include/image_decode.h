#ifndef OUROS_IMAGE_DECODE_H
#define OUROS_IMAGE_DECODE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { IMAGE_DIMENSION_MAX = 4096, IMAGE_PIXELS_MAX = 4194304 };
struct image_info {
    uint32_t width, height;
    size_t scratch;
};
bool image_probe(const void *, size_t, struct image_info *);
/* The input, output and scratch buffers are disjoint. Pixels are 0xAARRGGBB. */
bool image_decode(const void *, size_t, uint32_t *, size_t pixels, void *, size_t scratch);
#endif
