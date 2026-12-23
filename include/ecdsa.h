#ifndef OS_ECDSA_H
#define OS_ECDSA_H
#include <stdbool.h>
#include <stddef.h>
/* P-256 ECDSA with SHA-256-sized digests. All values are big-endian. */
bool ecdsa_p256_verify(const unsigned char key[64],const unsigned char hash[32],const unsigned char r[32],const unsigned char s[32]);
/* Decode the strictly encoded DER SEQUENCE of two positive P-256 scalars. */
bool ecdsa_p256_decode_der(const void *,size_t,unsigned char r[32],unsigned char s[32]);
/* Derive the RFC 6979 (HMAC-SHA-256) nonce for key and hash. Up to 64 bytes
 * of extra data are mixed in as RFC 6979 section 3.6 additional input. */
bool ecdsa_p256_nonce(const unsigned char key[32],const unsigned char hash[32],
                      const unsigned char *extra,size_t extra_bytes,unsigned char nonce[32]);
/* Sign with a hedged RFC 6979 nonce. Pass 32 fresh random bytes as entropy so
 * an observer cannot predict the nonce; NULL gives plain deterministic RFC
 * 6979 signatures. The nonce is never taken directly from entropy, so a weak
 * or repeated RNG output cannot repeat a nonce for different messages.
 * Scalar arithmetic on the key and nonce has no secret-dependent branches.
 * Returns the DER length, or 0 on invalid input. */
size_t ecdsa_p256_sign(const unsigned char key[32],const unsigned char entropy[32],
                       const unsigned char hash[32],unsigned char der[72]);
#endif
