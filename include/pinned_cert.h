#ifndef OS_PINNED_CERT_H
#define OS_PINNED_CERT_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "rsa_verify.h"

enum { PINNED_CERT_MAX = 2048 };
/* CERT_EXPIRED: a certificate in the path is outside its validity.
 * CERT_CONSTRAINT: CA flags, path length, key usage, purpose or name
 * constraints refuse the path. CERT_REVOKED: a supplied CRL from the issuer
 * lists the certificate, or is not current. */
enum cert_result { CERT_OK, CERT_FORMAT, CERT_NAME, CERT_SIGNATURE, CERT_EXPIRED, CERT_CONSTRAINT, CERT_REVOKED };
enum cert_key { CERT_KEY_P256, CERT_KEY_RSA, CERT_KEY_P384, CERT_KEY_ED25519 };
struct pinned_cert {
    /* key: P-256 x||y (64 bytes), P-384 x||y (96) or Ed25519 (32) */
    unsigned char digest[32], key[96];
    uint64_t not_before, not_after;
    /* A chain-validated RSA key references the caller's leaf DER. */
    struct rsa_public rsa;
    unsigned key_type;
};
enum { TLS13_CERT_CHAIN_MAX = 4 };
enum { TLS13_BUNDLE_MAX = 8 + TLS13_CERT_CHAIN_MAX * (2 + PINNED_CERT_MAX) + 32 };
#define TLS13_BUNDLE_PATH "/data/.tlsroots"
struct tls13_certificate {
    const void *der;
    size_t bytes;
};
size_t x509_read_bundle(const void *, size_t, uint64_t, struct tls13_certificate[TLS13_CERT_CHAIN_MAX]);
/* Trust anchors, optional DER CRLs and the time to validate at. */
struct x509_trust {
    const struct tls13_certificate *anchors, *crls;
    size_t count, crl_count;
    uint64_t now;
};
enum x509_purpose { X509_SERVER, X509_CLIENT };
/* RFC 5280 path validation (task 590): a server chain for host, or a client
 * chain (host may be NULL). ECDSA P-256/P-384, RSA PKCS#1 v1.5 and PSS
 * and Ed25519 signatures with SHA-2. */
enum cert_result x509_verify_path(
    const struct tls13_certificate *chain, size_t count, const struct x509_trust *, const char *host, enum x509_purpose,
    struct pinned_cert *);
enum cert_result x509_verify_chain(
    const struct tls13_certificate *, size_t, const struct tls13_certificate *, size_t, const char *, uint64_t,
    struct pinned_cert *);
/* Exact self-signed P-256/SHA-256 leaf for a DNS name. Callers authenticating
 * peers must use pinned_cert_verify_at() or verify pin and UTC validity via trust_check(). */
enum cert_result pinned_cert_verify(const void *, size_t, const char *, struct pinned_cert *);
enum cert_result pinned_cert_verify_at(const void *, size_t, const char *, uint64_t now, struct pinned_cert *);
bool cert_dns_match(const void *pattern, size_t pattern_bytes, const void *host, size_t host_bytes);
#endif
