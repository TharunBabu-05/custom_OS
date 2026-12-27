#ifndef OUROS_BLAKE2S_H
#define OUROS_BLAKE2S_H
/* BLAKE2s (RFC 7693), unkeyed or keyed, 1 to 32 output bytes (task 589). */
#include <stddef.h>
#include <stdint.h>
struct blake2s {
    uint32_t h[8], t[2];
    uint8_t buffer[64];
    size_t used, out_bytes;
};
void blake2s_init(struct blake2s *, size_t out_bytes, const void *key, size_t key_bytes);
void blake2s_update(struct blake2s *, const void *data, size_t bytes);
void blake2s_final(struct blake2s *, uint8_t *out);
void blake2s(uint8_t *out, size_t out_bytes, const void *key, size_t key_bytes, const void *data, size_t bytes);
#endif
