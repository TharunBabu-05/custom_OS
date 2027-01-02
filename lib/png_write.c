/* PNG writer (task 673); see png_write.h. gzip_pack's output is a 10-byte
 * header, raw DEFLATE and an 8-byte trailer: the DEFLATE part is rewrapped
 * as zlib (RFC 1950) with an Adler-32 checksum. */
#include "png_write.h"
#include "compress.h"

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static uint32_t adler32(const unsigned char *p, size_t n)
{
    uint32_t a = 1, b = 0;
    while (n) {
        size_t block = n < 5552 ? n : 5552;
        n -= block;
        while (block--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

size_t png_write_scratch(uint32_t width, uint32_t height)
{
    size_t raw = (size_t)height * (1 + 4 * (size_t)width);
    return raw + raw + raw / 100 + 1024;
}

/* Writes a chunk header and, once the data is in place, its CRC. */
static size_t chunk(unsigned char *out, const char *type, size_t data_bytes)
{
    put32(out, (uint32_t)data_bytes);
    for (int i = 0; i < 4; ++i) { out[4 + i] = (unsigned char)type[i]; }
    put32(out + 8 + data_bytes, compression_crc32(out + 4, 4 + data_bytes));
    return 12 + data_bytes;
}

size_t png_write(
    const uint32_t *pixels, uint32_t width, uint32_t height, unsigned char *out, size_t capacity,
    unsigned char *scratch, size_t scratch_bytes)
{
    if (!width || !height || scratch_bytes < png_write_scratch(width, height)) { return 0; }
    size_t stride = 1 + 4 * (size_t)width, raw_bytes = stride * height;
    for (uint32_t y = 0; y < height; ++y) {
        unsigned char *row = scratch + y * stride;
        row[0] = 0; /* filter type None */
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t px = pixels[(size_t)y * width + x];
            row[1 + 4 * x] = (unsigned char)(px >> 16);
            row[2 + 4 * x] = (unsigned char)(px >> 8);
            row[3 + 4 * x] = (unsigned char)px;
            row[4 + 4 * x] = (unsigned char)(px >> 24);
        }
    }
    unsigned char *gz = scratch + raw_bytes;
    size_t gz_bytes;
    if (!gzip_pack(scratch, raw_bytes, gz, scratch_bytes - raw_bytes, &gz_bytes) || gz_bytes < 18) { return 0; }
    size_t deflate_bytes = gz_bytes - 18, idat_bytes = 2 + deflate_bytes + 4;
    size_t total = 8 + (12 + 13) + (12 + idat_bytes) + 12;
    if (total > capacity) { return 0; }
    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    for (int i = 0; i < 8; ++i) { out[i] = signature[i]; }
    size_t at = 8;
    unsigned char *ihdr = out + at + 8;
    put32(ihdr, width);
    put32(ihdr + 4, height);
    ihdr[8] = 8; /* bit depth */
    ihdr[9] = 6; /* RGBA */
    ihdr[10] = 0; /* deflate */
    ihdr[11] = 0; /* adaptive filtering */
    ihdr[12] = 0; /* no interlace */
    at += chunk(out + at, "IHDR", 13);
    unsigned char *idat = out + at + 8;
    idat[0] = 0x78; /* 32 KiB window, deflate */
    idat[1] = 0x01; /* (0x78 * 256 + 0x01) % 31 == 0 */
    for (size_t i = 0; i < deflate_bytes; ++i) { idat[2 + i] = gz[10 + i]; }
    put32(idat + 2 + deflate_bytes, adler32(scratch, raw_bytes));
    at += chunk(out + at, "IDAT", idat_bytes);
    at += chunk(out + at, "IEND", 0);
    return at;
}
