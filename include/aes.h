#ifndef OS_AES_H
#define OS_AES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct aes_key {
    unsigned char schedule[240];
    unsigned features, rounds;
};
/* Prepare a validated 16- or 32-byte AES key. */
void aes_prepare(struct aes_key *, const unsigned char *key, unsigned bytes);
void aes_prepared(const struct aes_key *, const unsigned char in[16], unsigned char out[16]);
struct aes256_xts {
    unsigned char data[240], tweak[240];
};
bool aes256_xts_init(struct aes256_xts *, const unsigned char key[64]);
void aes256_xts_sector(const struct aes256_xts *, uint64_t sector, unsigned char bytes[512], bool decrypt);
/* Original AES-128 primitives. Fixed GF(256) inversion replaces secret-indexed
 * S-box tables. Source-level discipline is not an independent timing audit.
 * Block operations permit in-place input/output. CMAC permits message/output
 * overlap. All temporary expanded keys are erased. */
bool aes128_encrypt(const unsigned char key[16], const unsigned char input[16], unsigned char output[16]);
bool aes128_decrypt(const unsigned char key[16], const unsigned char input[16], unsigned char output[16]);
bool aes128_cmac(const unsigned char key[16], const void *, size_t, unsigned char output[16]);
/* RFC3394 integrity-checked unwrap, 2..64 blocks, no RFC5649 padding.
 * Output may not overlap inputs. Bounded provided output is erased on failure. */
bool aes128_unwrap(
    const unsigned char key[16], const void *wrapped, size_t length, void *output, size_t capacity, size_t *actual);
bool aes128_selftest(void);
#endif
