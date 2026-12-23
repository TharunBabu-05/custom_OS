#ifndef OS_RSA_VERIFY_H
#define OS_RSA_VERIFY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RSA_MIN_BYTES = 256, RSA_MAX_BYTES = 512 };
struct rsa_public {
    const unsigned char *modulus;
    size_t bytes;
    uint32_t exponent;
};
bool rsa_sha256_verify(
    const struct rsa_public *, const unsigned char digest[32], const unsigned char *signature, size_t bytes, bool pss);
#endif
