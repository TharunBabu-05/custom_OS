/* Package delta application (task 607); see include/package_delta.h. */
#include "package_delta.h"

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

bool package_delta_apply(
    const unsigned char *base, size_t base_bytes, const unsigned char *delta, size_t delta_bytes, unsigned char *out,
    size_t out_bytes)
{
    size_t at = 0, made = 0;
    while (at < delta_bytes) {
        unsigned op = delta[at++];
        if (op == PACKAGE_DELTA_COPY) {
            if (delta_bytes - at < 8) { return false; }
            uint32_t offset = le32(delta + at), length = le32(delta + at + 4);
            at += 8;
            if (!length || offset > base_bytes || length > base_bytes - offset || length > out_bytes - made) {
                return false;
            }
            for (uint32_t i = 0; i < length; ++i) { out[made + i] = base[offset + i]; }
            made += length;
        } else if (op == PACKAGE_DELTA_ADD) {
            if (delta_bytes - at < 4) { return false; }
            uint32_t length = le32(delta + at);
            at += 4;
            if (!length || length > delta_bytes - at || length > out_bytes - made) { return false; }
            for (uint32_t i = 0; i < length; ++i) { out[made + i] = delta[at + i]; }
            at += length;
            made += length;
        } else {
            return false;
        }
    }
    return made == out_bytes;
}
