#ifndef OS_SIGVERIFY_H
#define OS_SIGVERIFY_H
/* Signature verification beyond P-256/SHA-256 (task 590): ECDSA P-384,
 * Ed25519 and RSA PKCS#1 v1.5 or PSS with SHA-256, SHA-384 or SHA-512.
 * These check public data only, so they are not constant time; nothing
 * here may handle a private key. */
#include <stdbool.h>
#include <stddef.h>
#include "rsa_verify.h"

enum sig_hash { SIG_SHA256 = 32, SIG_SHA384 = 48, SIG_SHA512 = 64 };
/* The digest of data with the given hash; its length is the hash value. */
void sig_digest(enum sig_hash, const void *data, size_t bytes, unsigned char out[64]);

/* An uncompressed P-384 point, x then y, 48 bytes each, on the curve. */
bool p384_point_valid(const unsigned char point[96]);
/* r and s are 48-byte big-endian scalars; digest is any SHA-2 output. */
bool ecdsa_p384_verify(
    const unsigned char point[96], const unsigned char *digest, size_t digest_bytes, const unsigned char r[48],
    const unsigned char s[48]);
/* A DER ECDSA-Sig-Value into two scalars of `bytes` each (32 or 48). */
bool ecdsa_decode_der(const void *, size_t, size_t bytes, unsigned char *r, unsigned char *s);

/* RFC 8032 Ed25519 (cofactorless, as OpenSSL checks it). */
bool ed25519_verify(
    const unsigned char public_key[32], const void *message, size_t bytes, const unsigned char signature[64]);

/* RSA with digest = hash(message). PSS uses MGF1 with the same hash and a
 * salt of salt_bytes. */
bool rsa_verify_digest(
    const struct rsa_public *, enum sig_hash, const unsigned char *digest, const unsigned char *signature, size_t bytes,
    bool pss, size_t salt_bytes);
#endif
