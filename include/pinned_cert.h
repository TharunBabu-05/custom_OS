#ifndef OS_PINNED_CERT_H
#define OS_PINNED_CERT_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "rsa_verify.h"

enum { PINNED_CERT_MAX = 2048 };
enum cert_result { CERT_OK, CERT_FORMAT, CERT_NAME, CERT_SIGNATURE };
struct pinned_cert {
    unsigned char digest[32], key[64];
    uint64_t not_before, not_after;
    /* A chain-validated RSA key references the caller's leaf DER. */
    struct rsa_public rsa;
};
enum { TLS13_CERT_CHAIN_MAX = 4 };
enum { TLS13_BUNDLE_MAX = 8 + TLS13_CERT_CHAIN_MAX * (2 + PINNED_CERT_MAX) + 32 };
#define TLS13_BUNDLE_PATH "/data/.tlsroots"
struct tls13_certificate {
    const void *der;
    size_t bytes;
};
size_t x509_read_bundle(const void *, size_t, uint64_t, struct tls13_certificate[TLS13_CERT_CHAIN_MAX]);
enum cert_result x509_verify_chain(
    const struct tls13_certificate *, size_t, const struct tls13_certificate *, size_t, const char *, uint64_t,
    struct pinned_cert *);
/* Exact self-signed P-256/SHA-256 leaf for a DNS name. Callers authenticating
 * peers must use pinned_cert_verify_at() or verify pin and UTC validity via trust_check(). */
enum cert_result pinned_cert_verify(const void *, size_t, const char *, struct pinned_cert *);
enum cert_result pinned_cert_verify_at(const void *, size_t, const char *, uint64_t now, struct pinned_cert *);
bool cert_dns_match(const void *pattern, size_t pattern_bytes, const void *host, size_t host_bytes);
#endif
