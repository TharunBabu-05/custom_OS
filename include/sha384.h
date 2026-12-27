#ifndef OS_SHA384_H
#define OS_SHA384_H
#include <stddef.h>
#include <stdint.h>

struct sha384 {
    uint64_t state[8], lower_bytes, upper_bytes;
    unsigned char block[128];
};
void sha384_init(struct sha384 *);
void sha384_update(struct sha384 *, const void *, size_t);
void sha384_final(struct sha384 *, unsigned char digest[48]);
/* SHA-512 shares the state, block function and sha384_update. */
void sha512_init(struct sha384 *);
void sha512_final(struct sha384 *, unsigned char digest[64]);
#endif
