
#include "gfx3d.h"
#include <stdbool.h>
#include <stddef.h>

static bool valid(const struct gfx3d_surface *s)
{
    return s && s->pixels && s->depth && s->width && s->height && s->width <= 4096 && s->height <= 4096 &&
        s->stride >= s->width && s->stride <= 4096;
}

void gfx3d_clear(const struct gfx3d_surface *s, uint32_t color)
{
    if (!valid(s)) { return; }
    for (unsigned y = 0; y < s->height; ++y) {
        for (unsigned x = 0; x < s->width; ++x) {
            size_t at = (size_t)y * s->stride + x;
            s->pixels[at] = color;
            s->depth[at] = 0;
        }
    }
}

static int64_t edge(struct gfx3d_vertex a, struct gfx3d_vertex b, int x, int y)
{ return (int64_t)(b.x - a.x) * (y - a.y) - (int64_t)(b.y - a.y) * (x - a.x); }

static bool top_left(struct gfx3d_vertex a, struct gfx3d_vertex b) { return b.y < a.y || (b.y == a.y && b.x > a.x); }

static int minimum(int a, int b) { return a < b ? a : b; }
static int maximum(int a, int b) { return a > b ? a : b; }

static uint32_t shade(uint32_t color, unsigned light)
{
    uint32_t result = 0xff000000;
    for (unsigned shift = 0; shift < 24; shift += 8) { result |= ((color >> shift & 255) * light / 255) << shift; }
    return result;
}

void gfx3d_triangle(
    const struct gfx3d_surface *s, struct gfx3d_vertex a, struct gfx3d_vertex b, struct gfx3d_vertex c,
    const struct gfx3d_texture *image)
{
    if (!valid(s) || !image || !image->pixels || !image->width || !image->height || image->width > 4096 ||
        image->height > 4096) {
        return;
    }
    const struct gfx3d_vertex input[] = {a, b, c};
    for (unsigned i = 0; i < 3; ++i) {
        if (input[i].x < -(8192 * 256) || input[i].x > 8192 * 256 || input[i].y < -(8192 * 256) ||
            input[i].y > 8192 * 256 || !input[i].depth || input[i].depth > 65535) {
            return;
        }
    }
    int64_t area = edge(a, b, c.x, c.y);
    if (!area) { return; }
    if (area < 0) {
        struct gfx3d_vertex temp = b;
        b = c;
        c = temp;
        area = -area;
    }
    int left = maximum(0, minimum(a.x, minimum(b.x, c.x)) / 256);
    int top = maximum(0, minimum(a.y, minimum(b.y, c.y)) / 256);
    int right = minimum((int)s->width - 1, maximum(a.x, maximum(b.x, c.x)) / 256);
    int bottom = minimum((int)s->height - 1, maximum(a.y, maximum(b.y, c.y)) / 256);
    int bias_a = top_left(b, c) ? 0 : 1, bias_b = top_left(c, a) ? 0 : 1, bias_c = top_left(a, b) ? 0 : 1;
    int64_t dx_a = 256LL * (b.y - c.y), dx_b = 256LL * (c.y - a.y), dx_c = 256LL * (a.y - b.y);
    for (int y = top; y <= bottom; ++y) {
        int px = left * 256 + 128, py = y * 256 + 128;
        int64_t wa = edge(b, c, px, py), wb = edge(c, a, px, py), wc = edge(a, b, px, py);
        for (int x = left; x <= right; ++x, wa += dx_a, wb += dx_b, wc += dx_c) {
            if (wa < bias_a || wb < bias_b || wc < bias_c) { continue; }
            /* Normalize the weights before multiplying by interpolants.
             * This bounds the products even for clipped large triangles. */
            uint64_t fa = (uint64_t)wa * 65536 / (uint64_t)area, fb = (uint64_t)wb * 65536 / (uint64_t)area;
            uint64_t fc = 65536 - fa - fb;
            uint64_t za = fa * a.depth, zb = fb * b.depth, zc = fc * c.depth, z = za + zb + zc;
            uint32_t depth = (uint32_t)z;
            size_t at = (size_t)y * s->stride + (unsigned)x;
            if (depth <= s->depth[at]) { continue; }
            unsigned u = (unsigned)((za * a.u + zb * b.u + zc * c.u) / z);
            unsigned v = (unsigned)((za * a.v + zb * b.v + zc * c.v) / z);
            unsigned light = (unsigned)((fa * a.light + fb * b.light + fc * c.light) >> 16);
            unsigned tx = u * image->width >> 16, ty = v * image->height >> 16;
            s->pixels[at] = shade(image->pixels[(size_t)ty * image->width + tx], light);
            s->depth[at] = depth;
        }
    }
}

static int wave(unsigned phase)
{
    /* Integer parabolic sine approximation over a half turn. */
    int x = (int)(phase & 511);
    int height = x * (512 - x) / 2;
    return phase & 512 ? -height : height;
}

void gfx3d_cube(const struct gfx3d_surface *s, unsigned phase)
{
    if (!valid(s)) { return; }
    gfx3d_clear(s, 0xff111c2b);
    static const int8_t model[8][3] = {{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
                                       {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1}};
    static const uint8_t faces[6][4] = {{0, 1, 2, 3}, {5, 4, 7, 6}, {4, 0, 3, 7},
                                        {1, 5, 6, 2}, {3, 2, 6, 7}, {4, 5, 1, 0}};
    static const uint32_t colors[] = {0x5bd6cf, 0xf9b468, 0x68a2f3, 0xa491e9, 0x90d699, 0xe68291};
    int sy = wave(phase), cy = wave(phase + 256), sx = wave(92 + phase / 3), cx = wave(348 + phase / 3);
    struct gfx3d_vertex vertex[8];
    unsigned span = s->width < s->height ? s->width : s->height;
    for (unsigned i = 0; i < 8; ++i) {
        int x = (model[i][0] * cy + model[i][2] * sy) / 128;
        int z = (model[i][2] * cy - model[i][0] * sy) / 128;
        int y = (model[i][1] * cx) / 128 - (z * sx) / 32768;
        z = 1024 + (model[i][1] * sx) / 128 + (z * cx) / 32768;
        int f = (int)span * 256;
        vertex[i] = (struct gfx3d_vertex){
            .x = (int)s->width * 128 + (int)((int64_t)x * f / z),
            .y = (int)s->height * 128 - (int)((int64_t)y * f / z),
            .depth = (uint32_t)(33554432 / z)};
        if (vertex[i].depth > 65535) { vertex[i].depth = 65535; }
    }
    for (unsigned face = 0; face < 6; ++face) {
        struct gfx3d_vertex q[4];
        for (unsigned i = 0; i < 4; ++i) {
            q[i] = vertex[faces[face][i]];
            q[i].u = (i == 1 || i == 2) ? 65535 : 0;
            q[i].v = i >= 2 ? 65535 : 0;
            q[i].light = (uint8_t)(138 + (faces[face][i] * 17 + face * 11) % 116);
        }
        uint32_t texels[16];
        for (unsigned i = 0; i < 16; ++i) { texels[i] = shade(colors[face], (i + i / 4) & 1 ? 164 : 255); }
        struct gfx3d_texture texture = {texels, 4, 4};
        gfx3d_triangle(s, q[0], q[1], q[2], &texture);
        gfx3d_triangle(s, q[0], q[2], q[3], &texture);
    }
}
