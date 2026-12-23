
#ifndef OUROS_GFX3D_H
#define OUROS_GFX3D_H
#include <stdint.h>
struct gfx3d_surface {
    uint32_t *pixels, *depth;
    unsigned width, height, stride;
};
/* Projected coordinates use Q8 pixels. Depth is reciprocal camera depth.
 * u and v are unsigned 16-bit normalized texture coordinates. */
struct gfx3d_vertex {
    int x, y;
    uint32_t depth;
    uint16_t u, v;
    uint8_t light;
};
struct gfx3d_texture {
    const uint32_t *pixels;
    unsigned width, height;
};
void gfx3d_clear(const struct gfx3d_surface *, uint32_t color);
void gfx3d_triangle(
    const struct gfx3d_surface *, struct gfx3d_vertex a, struct gfx3d_vertex b, struct gfx3d_vertex c,
    const struct gfx3d_texture *);
void gfx3d_cube(const struct gfx3d_surface *, unsigned phase);
#endif
