#ifndef OUROS_HMAC_H
#define OUROS_HMAC_H
/* Streaming HMAC (RFC 2104) over SHA-256, SHA-384 and SHA-512, and HKDF
 * (RFC 5869) on each of them (task 679). */
#include "sha256.h"
#include "sha384.h"
#include <stdbool.h>

enum hmac_hash { HMAC_SHA256, HMAC_SHA384, HMAC_SHA512 };
enum { HMAC_MAX_BYTES = 64 };
struct hmac {
    unsigned hash;
    union {
        struct sha256 s256;
        struct sha384 s512;
    } inner, outer;
};
/* The digest length in bytes, or 0 for an unknown hash. */
size_t hmac_size(enum hmac_hash);
bool hmac_init(struct hmac *, enum hmac_hash, const void *key, size_t key_bytes);
void hmac_update(struct hmac *, const void *data, size_t bytes);
/* Writes hmac_size() bytes and wipes the state. */
void hmac_final(struct hmac *, uint8_t *out);
bool hmac(enum hmac_hash, const void *key, size_t key_bytes, const void *data, size_t bytes, uint8_t *out);
/* PRK = HMAC(salt, IKM); an empty salt is hmac_size() zero bytes. */
bool hkdf_extract(enum hmac_hash, const void *salt, size_t salt_bytes, const void *ikm, size_t ikm_bytes, uint8_t *prk);
/* OKM of 1 to 255 * hmac_size() bytes; prk must be at least hmac_size() bytes. */
bool hkdf_expand(
    enum hmac_hash, const void *prk, size_t prk_bytes, const void *info, size_t info_bytes, uint8_t *out, size_t bytes);
bool hkdf(
    enum hmac_hash, const void *salt, size_t salt_bytes, const void *ikm, size_t ikm_bytes, const void *info,
    size_t info_bytes, uint8_t *out, size_t bytes);
#endif
