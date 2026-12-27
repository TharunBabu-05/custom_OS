/* ECDSA P-384, Ed25519, RSA SHA-384/512 and SHA-512 checks (task 590)
 * against OpenSSL-made vectors; every corrupted copy must be refused. */
#include "sha384.h"
#include "sigverify.h"
#include "fixtures/sigverify_vectors.h"
#include <stdio.h>
#include <string.h>

static int failures;
static void check(bool condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

static void sha512_vectors(void)
{
    static const unsigned char abc[64] = {0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73, 0x49, 0xae,
                                          0x20, 0x41, 0x31, 0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2, 0x0a, 0x9e,
                                          0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a, 0x21, 0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1,
                                          0xa8, 0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd, 0x45, 0x4d, 0x44, 0x23,
                                          0x64, 0x3c, 0xe8, 0x0e, 0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f};
    unsigned char out[64];
    sig_digest(SIG_SHA512, "abc", 3, out);
    check(!memcmp(out, abc, 64), "SHA-512 of abc");
    sig_digest(SIG_SHA512, MESSAGE, sizeof(MESSAGE), out);
    check(!memcmp(out, MESSAGE_SHA512, 64), "SHA-512 of the vector message");
    sig_digest(SIG_SHA384, MESSAGE, sizeof(MESSAGE), out);
    check(!memcmp(out, MESSAGE_SHA384, 48), "SHA-384 of the vector message");
    /* A message crossing the 112-byte padding boundary and several blocks. */
    unsigned char long_message[300];
    for (unsigned i = 0; i < sizeof(long_message); ++i) { long_message[i] = (unsigned char)i; }
    struct sha384 split;
    unsigned char whole[64], parts[64];
    sig_digest(SIG_SHA512, long_message, sizeof(long_message), whole);
    sha512_init(&split);
    sha384_update(&split, long_message, 113);
    sha384_update(&split, long_message + 113, sizeof(long_message) - 113);
    sha512_final(&split, parts);
    check(!memcmp(whole, parts, 64), "SHA-512 split updates");
}

static void p384_vectors(void)
{
    unsigned char r[48], s[48], point[96];
    check(p384_point_valid(P384_PUBLIC), "P-384 public key on the curve");
    memcpy(point, P384_PUBLIC, sizeof(point));
    point[95] ^= 1;
    check(!p384_point_valid(point), "P-384 off-curve point refused");
    check(ecdsa_decode_der(P384_SHA384_SIG, sizeof(P384_SHA384_SIG), 48, r, s), "P-384 DER signature decodes");
    check(ecdsa_p384_verify(P384_PUBLIC, MESSAGE_SHA384, 48, r, s), "P-384 SHA-384 signature verifies");
    unsigned char digest[48];
    memcpy(digest, MESSAGE_SHA384, 48);
    digest[0] ^= 0x80;
    check(!ecdsa_p384_verify(P384_PUBLIC, digest, 48, r, s), "P-384 refuses another digest");
    s[47] ^= 1;
    check(!ecdsa_p384_verify(P384_PUBLIC, MESSAGE_SHA384, 48, r, s), "P-384 refuses a changed s");
    s[47] ^= 1;
    check(!ecdsa_p384_verify(point, MESSAGE_SHA384, 48, r, s), "P-384 refuses an off-curve key");
    check(ecdsa_decode_der(P384_SHA256_SIG, sizeof(P384_SHA256_SIG), 48, r, s), "P-384 SHA-256 signature decodes");
    check(ecdsa_p384_verify(P384_PUBLIC, MESSAGE_SHA256, 32, r, s), "P-384 SHA-256 signature verifies");
    check(!ecdsa_p384_verify(P384_PUBLIC, MESSAGE_SHA384, 48, r, s), "P-384 refuses the wrong hash");
    memset(r, 0, sizeof(r));
    check(!ecdsa_p384_verify(P384_PUBLIC, MESSAGE_SHA256, 32, r, s), "P-384 refuses r = 0");
    check(!ecdsa_decode_der(P384_SHA384_SIG, sizeof(P384_SHA384_SIG) - 1, 48, r, s), "truncated DER refused");
}

static void ed25519_vectors(void)
{
    unsigned char signature[64], key[32];
    check(ed25519_verify(ED25519_PUBLIC, MESSAGE, sizeof(MESSAGE), ED25519_SIG), "Ed25519 signature verifies");
    check(ed25519_verify(ED25519_PUBLIC, "x", 1, ED25519_SHORT_SIG), "Ed25519 one-byte message verifies");
    check(!ed25519_verify(ED25519_PUBLIC, MESSAGE, sizeof(MESSAGE) - 1, ED25519_SIG), "Ed25519 refuses a change");
    for (unsigned at = 0; at < 64; at += 7) {
        memcpy(signature, ED25519_SIG, 64);
        signature[at] ^= 0x10;
        check(!ed25519_verify(ED25519_PUBLIC, MESSAGE, sizeof(MESSAGE), signature), "Ed25519 refuses a bit flip");
    }
    memcpy(key, ED25519_PUBLIC, 32);
    key[3] ^= 4;
    check(!ed25519_verify(key, MESSAGE, sizeof(MESSAGE), ED25519_SIG), "Ed25519 refuses another key");
    /* S + L is the same scalar but not canonical, so it must be refused. */
    static const unsigned char order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                            0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                                            0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};
    memcpy(signature, ED25519_SIG, 64);
    unsigned carry = 0;
    for (unsigned i = 0; i < 32; ++i) {
        carry += signature[32 + i] + order[i];
        signature[32 + i] = (unsigned char)carry;
        carry >>= 8;
    }
    check(!carry && !ed25519_verify(ED25519_PUBLIC, MESSAGE, sizeof(MESSAGE), signature), "Ed25519 refuses S + L");
}

static void rsa_vectors(void)
{
    struct rsa_public key = {RSA_MODULUS, sizeof(RSA_MODULUS), 65537};
    struct {
        enum sig_hash hash;
        const unsigned char *digest, *v15, *pss;
    } cases[] = {
        {SIG_SHA256, MESSAGE_SHA256, RSA_V15_SHA256_SIG, RSA_PSS_SHA256_SIG},
        {SIG_SHA384, MESSAGE_SHA384, RSA_V15_SHA384_SIG, RSA_PSS_SHA384_SIG},
        {SIG_SHA512, MESSAGE_SHA512, RSA_V15_SHA512_SIG, RSA_PSS_SHA512_SIG}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        size_t h = (size_t)cases[i].hash;
        unsigned char signature[256];
        check(
            rsa_verify_digest(&key, cases[i].hash, cases[i].digest, cases[i].v15, 256, false, 0),
            "RSA PKCS#1 v1.5 verifies");
        check(rsa_verify_digest(&key, cases[i].hash, cases[i].digest, cases[i].pss, 256, true, h), "RSA-PSS verifies");
        check(
            !rsa_verify_digest(&key, cases[i].hash, cases[i].digest, cases[i].pss, 256, false, 0),
            "PSS signature refused as v1.5");
        check(
            !rsa_verify_digest(&key, cases[i].hash, cases[i].digest, cases[i].v15, 256, true, h),
            "v1.5 signature refused as PSS");
        check(
            !rsa_verify_digest(&key, cases[i].hash, cases[i].digest, cases[i].pss, 256, true, h - 1),
            "RSA-PSS refuses another salt length");
        memcpy(signature, cases[i].pss, 256);
        signature[100] ^= 1;
        check(
            !rsa_verify_digest(&key, cases[i].hash, cases[i].digest, signature, 256, true, h),
            "RSA-PSS refuses a bit flip");
        memcpy(signature, cases[i].v15, 256);
        signature[200] ^= 1;
        check(
            !rsa_verify_digest(&key, cases[i].hash, cases[i].digest, signature, 256, false, 0),
            "RSA v1.5 refuses a bit flip");
    }
    check(rsa_sha256_verify(&key, MESSAGE_SHA256, RSA_V15_SHA256_SIG, 256, false), "SHA-256 wrapper agrees");
    check(
        !rsa_verify_digest(&key, SIG_SHA384, MESSAGE_SHA256, RSA_V15_SHA256_SIG, 256, false, 0),
        "RSA refuses the wrong hash");
}

int main(void)
{
    sha512_vectors();
    p384_vectors();
    ed25519_vectors();
    rsa_vectors();
    if (failures) {
        printf("FAIL: %d signature checks\n", failures);
        return 1;
    }
    puts("PASS: SHA-512, ECDSA P-384, Ed25519 and RSA SHA-2 PKCS#1 v1.5 and PSS vectors.");
    return 0;
}
