#ifndef OUROS_BLAKE2B_H
#define OUROS_BLAKE2B_H
/* BLAKE2b (RFC 7693) with keys of up to 64 bytes and digests of 1 to 64
 * bytes (task 677). */
#include <stddef.h>
#include <stdint.h>

struct blake2b {
    uint64_t h[8], t[2];
    uint8_t buffer[128];
    size_t used, out_bytes;
};
void blake2b_init(struct blake2b *, size_t out_bytes, const void *key, size_t key_bytes);
void blake2b_update(struct blake2b *, const void *data, size_t bytes);
void blake2b_final(struct blake2b *, uint8_t *out);
void blake2b(uint8_t *out, size_t out_bytes, const void *key, size_t key_bytes, const void *data, size_t bytes);
#endif
