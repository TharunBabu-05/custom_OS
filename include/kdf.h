#ifndef OUROS_KDF_H
#define OUROS_KDF_H
/* PBKDF2-HMAC-SHA-256 (RFC 8018) and scrypt (RFC 7914) (task 678). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Derives bytes (1 to (2^32-1)*32) of key with iterations >= 1. */
bool pbkdf2_sha256(
    const void *password, size_t password_bytes, const void *salt, size_t salt_bytes, uint32_t iterations, uint8_t *out,
    size_t bytes);
/* The work area scrypt needs: 128*r*(N + p + 2) bytes, or 0 when the
 * parameters are invalid (N a power of two above 1 and below 2^(16r),
 * r and p at least 1, r*p below 2^30) or the size overflows. */
size_t scrypt_work_bytes(uint64_t n, uint32_t r, uint32_t p);
/* work is 4-byte aligned and at least scrypt_work_bytes(n, r, p) long; it
 * is wiped before the call returns. */
bool scrypt(
    const void *password, size_t password_bytes, const void *salt, size_t salt_bytes, uint64_t n, uint32_t r,
    uint32_t p, void *work, size_t work_bytes, uint8_t *out, size_t bytes);
#endif
