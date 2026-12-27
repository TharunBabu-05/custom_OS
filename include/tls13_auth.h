#ifndef OS_TLS13_AUTH_H
#define OS_TLS13_AUTH_H
#include <stdbool.h>
#include <stddef.h>
#include "pinned_cert.h"

enum { TLS13_TRANSCRIPT_MAX = 4096 };
enum tls13_auth_result {
    TLS13_AUTH_OK,
    TLS13_AUTH_FORMAT,
    TLS13_AUTH_CERTIFICATE,
    TLS13_AUTH_NAME,
    TLS13_AUTH_TRUST,
    TLS13_AUTH_SIGNATURE,
    TLS13_AUTH_FINISHED
};
typedef bool (*tls13_trust_fn)(const struct pinned_cert *, void *);
struct tls13_identity;
struct tls13_roots {
    const struct tls13_certificate *anchors;
    size_t count;
    uint64_t now;
    /* Optional DER CRLs checked against the peer's path (task 590). */
    const struct tls13_certificate *crls;
    size_t crl_count;
    /* A client certificate for servers that request one (task 590). */
    const struct tls13_identity *identity;
};
enum {
    TLS13_P256 = 23,
    TLS13_X25519 = 29,
    TLS13_ECDSA_P256_SHA256 = 0x0403,
    TLS13_ECDSA_P384_SHA384 = 0x0503,
    TLS13_RSA_PSS_SHA256 = 0x0804,
    TLS13_RSA_PSS_SHA384 = 0x0805,
    TLS13_RSA_PSS_SHA512 = 0x0806,
    TLS13_ED25519 = 0x0807
};
struct tls13_server_params {
    const unsigned char *share;
    unsigned suite, group;
    bool resumed;
};
bool tls13_server_parameters(const void *hellos, size_t bytes, struct tls13_server_params *);

/* Authenticate a bounded plaintext handshake through server Finished. The
 * caller supplies the handshake traffic secret for this connection and the
 * leaf trust policy. These wrappers accept a SHA-256 traffic secret. */
enum tls13_auth_result tls13_authenticate(
    const void *transcript, size_t bytes, const unsigned char secret[32], const char *name, tls13_trust_fn trust,
    void *context);
enum tls13_auth_result tls13_authenticate_chain(
    const void *, size_t, const unsigned char secret[32], const char *, const struct tls13_roots *);
void tls13_certificate_verify_hash(const unsigned char transcript[32], unsigned char digest[32]);
/* SHA-256 of a CertificateVerify's signed content for either side's context
 * ("TLS 1.3, server CertificateVerify" or the client one). */
void tls13_certificate_verify_digest(
    const char *context, const unsigned char *transcript_hash, size_t bytes, unsigned char digest[32]);
/* A CertificateRequest body: valid, and whether it accepts ECDSA P-256. */
bool tls13_certificate_request(const void *body, size_t bytes, bool *ecdsa_p256);
/* A client's Certificate and CertificateVerify starting at transcript +
 * certificate (task 590): the chain must reach one of clients' anchors for
 * the client purpose. On success *finished is where its Finished starts and
 * peer receives the leaf's SHA-256. */
enum tls13_auth_result tls13_authenticate_client(
    const void *transcript, size_t certificate, size_t length, unsigned suite, const struct tls13_roots *clients,
    unsigned char peer[32], size_t *finished);
enum tls13_auth_result tls13_authenticate_peer(
    const void *, size_t, const unsigned char *secret, size_t secret_bytes, const char *, tls13_trust_fn, void *,
    const struct tls13_roots *, unsigned *signature_scheme, uint64_t *valid_until);
#endif
