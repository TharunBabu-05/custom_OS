#include "tls13_auth.h"
#include "crypto.h"
#include "ecdsa.h"
#include "sigverify.h"
#include "tls13_keys.h"
#include <string.h>

struct bytes {
    const unsigned char *p;
    size_t n;
};

static bool take(struct bytes *in, size_t count, struct bytes *out)
{
    if (count > in->n) { return false; }
    *out = (struct bytes){in->p, count};
    in->p += count;
    in->n -= count;
    return true;
}

static bool vector(struct bytes *in, size_t width, struct bytes *out)
{
    struct bytes prefix;
    if (!take(in, width, &prefix)) { return false; }
    size_t length = 0;
    for (size_t i = 0; i < width; ++i) { length = (length << 8) | prefix.p[i]; }
    return take(in, length, out);
}

static unsigned u16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }

static bool extensions(struct bytes in)
{
    struct bytes list, tag, extension;
    if (!vector(&in, 2, &list) || in.n) { return false; }
    while (list.n) {
        if (!take(&list, 2, &tag) || !vector(&list, 2, &extension)) { return false; }
    }
    return true;
}

static bool client_hello(struct bytes in, struct bytes *session, struct bytes *suites)
{
    struct bytes prefix, compression;
    return take(&in, 34, &prefix) && u16(prefix.p) == 0x0303 && vector(&in, 1, session) && session->n <= 32 &&
        vector(&in, 2, suites) && suites->n && !(suites->n & 1) && vector(&in, 1, &compression) && compression.n == 1 &&
        !compression.p[0] && extensions(in);
}

static bool server_hello(struct bytes in, struct bytes session, struct bytes suites, struct tls13_server_params *out)
{
    static const unsigned char retry_random[32] = {0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c,
                                                   0x02, 0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb,
                                                   0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};
    struct bytes prefix, echo, suite, list, tag, extension;
    if (!take(&in, 34, &prefix) || u16(prefix.p) != 0x0303 || crypto_equal(prefix.p + 2, retry_random, 32) ||
        !vector(&in, 1, &echo) || echo.n != session.n || !crypto_equal(echo.p, session.p, echo.n) ||
        !take(&in, 3, &suite) || suite.p[2] || !vector(&in, 2, &list) || in.n) {
        return false;
    }
    unsigned selected = u16(suite.p);
    if (!tls13_hash_size(selected)) { return false; }
    bool offered = false;
    for (size_t i = 0; i < suites.n; i += 2) { offered |= u16(suites.p + i) == selected; }
    if (!offered) { return false; }
    bool version = false, share = false;
    out->resumed = false;
    while (list.n) {
        if (!take(&list, 2, &tag) || !vector(&list, 2, &extension)) { return false; }
        const unsigned char *data = extension.p;
        switch (u16(tag.p)) {
            case 43: /* supported_versions */
                if (version || extension.n != 2 || u16(data) != 0x0304) { return false; }
                version = true;
                break;
            case 51: /* key_share */
                if (share || extension.n < 4 || u16(data + 2) != extension.n - 4) { return false; }
                out->group = u16(data);
                if (out->group == TLS13_P256 && extension.n == 69 && data[4] == 4) {
                    out->share = data + 5;
                } else if (out->group == TLS13_X25519 && extension.n == 36) {
                    out->share = data + 4;
                } else {
                    return false;
                }
                share = true;
                break;
            case 41: /* pre_shared_key */
                if (out->resumed || extension.n != 2 || u16(data)) { return false; }
                out->resumed = true;
                break;
            default: return false;
        }
    }
    out->suite = selected;
    return version && share;
}

bool tls13_server_parameters(const void *hellos, size_t length, struct tls13_server_params *out)
{
    if (!hellos || !out || length > TLS13_TRANSCRIPT_MAX) { return false; }
    struct bytes in = {hellos, length}, type, client, server, session, suites;
    return take(&in, 1, &type) && *type.p == 1 && vector(&in, 3, &client) && take(&in, 1, &type) && *type.p == 2 &&
        vector(&in, 3, &server) && !in.n && client_hello(client, &session, &suites) &&
        server_hello(server, session, suites, out);
}

static size_t certificate(struct bytes in, struct tls13_certificate chain[TLS13_CERT_CHAIN_MAX])
{
    struct bytes request, list, extension;
    if (!vector(&in, 1, &request) || request.n || !vector(&in, 3, &list) || in.n) { return 0; }
    size_t count = 0;
    while (list.n) {
        struct bytes leaf;
        if (count == TLS13_CERT_CHAIN_MAX || !vector(&list, 3, &leaf) || !leaf.n || leaf.n > PINNED_CERT_MAX ||
            !vector(&list, 2, &extension) || extension.n) {
            return 0;
        }
        chain[count++] = (struct tls13_certificate){leaf.p, leaf.n};
    }
    return count;
}

void tls13_certificate_verify_digest(
    const char *context, const unsigned char *digest, size_t bytes, unsigned char signed_hash[32])
{
    unsigned char spaces[64];
    for (size_t i = 0; i < sizeof(spaces); ++i) { spaces[i] = 0x20; }
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, spaces, sizeof(spaces));
    size_t context_bytes = 1;
    while (context[context_bytes - 1]) { ++context_bytes; }
    sha256_update(&hash, context, context_bytes); /* Includes the zero separator. */
    sha256_update(&hash, digest, bytes);
    sha256_final(&hash, signed_hash);
}

void tls13_certificate_verify_hash(const unsigned char digest[32], unsigned char signed_hash[32])
{ tls13_certificate_verify_digest("TLS 1.3, server CertificateVerify", digest, 32, signed_hash); }

bool tls13_certificate_request(const void *body, size_t bytes, bool *ecdsa_p256)
{
    struct bytes in = {body, bytes}, context, list, tag, extension, schemes;
    bool seen = false;
    *ecdsa_p256 = false;
    if (!body || !vector(&in, 1, &context) || context.n || !vector(&in, 2, &list) || in.n) { return false; }
    while (list.n) {
        if (!take(&list, 2, &tag) || !vector(&list, 2, &extension)) { return false; }
        if (u16(tag.p) != 13) { continue; }
        if (seen || !vector(&extension, 2, &schemes) || extension.n || !schemes.n || (schemes.n & 1)) { return false; }
        seen = true;
        for (size_t i = 0; i < schemes.n; i += 2) { *ecdsa_p256 |= u16(schemes.p + i) == TLS13_ECDSA_P256_SHA256; }
    }
    return seen;
}

/* CertificateVerify (RFC 8446 4.4.3) for the schemes a key type allows. */
static bool certificate_verify_valid(
    const struct pinned_cert *cert, unsigned scheme, const char *context, const unsigned char *digest, size_t bytes,
    struct bytes signature)
{
    unsigned char content[64 + 34 + TLS13_HASH_MAX], hash[64], r[48], s[48];
    size_t context_bytes = 1, n;
    while (context[context_bytes - 1]) { ++context_bytes; }
    n = 64 + context_bytes + bytes;
    memset(content, 0x20, 64);
    memcpy(content + 64, context, context_bytes);
    memcpy(content + 64 + context_bytes, digest, bytes);
    switch (scheme) {
        case TLS13_ECDSA_P256_SHA256:
            sig_digest(SIG_SHA256, content, n, hash);
            return cert->key_type == CERT_KEY_P256 && ecdsa_p256_decode_der(signature.p, signature.n, r, s) &&
                ecdsa_p256_verify(cert->key, hash, r, s);
        case TLS13_ECDSA_P384_SHA384:
            sig_digest(SIG_SHA384, content, n, hash);
            return cert->key_type == CERT_KEY_P384 && ecdsa_decode_der(signature.p, signature.n, 48, r, s) &&
                ecdsa_p384_verify(cert->key, hash, 48, r, s);
        case TLS13_RSA_PSS_SHA256:
        case TLS13_RSA_PSS_SHA384:
        case TLS13_RSA_PSS_SHA512: {
            enum sig_hash h = scheme == TLS13_RSA_PSS_SHA256 ? SIG_SHA256
                : scheme == TLS13_RSA_PSS_SHA384             ? SIG_SHA384
                                                             : SIG_SHA512;
            sig_digest(h, content, n, hash);
            return cert->key_type == CERT_KEY_RSA &&
                rsa_verify_digest(&cert->rsa, h, hash, signature.p, signature.n, true, (size_t)h);
        }
        case TLS13_ED25519:
            return cert->key_type == CERT_KEY_ED25519 && signature.n == 64 &&
                ed25519_verify(cert->key, content, n, signature.p);
        default: return false;
    }
}

static bool
verify_finished(unsigned suite, const unsigned char *secret, const unsigned char *digest, struct bytes finished)
{
    unsigned char expected[TLS13_HASH_MAX];
    bool valid =
        tls13_suite_finished(suite, secret, digest, expected) && crypto_equal(expected, finished.p, finished.n);
    crypto_wipe(expected, sizeof(expected));
    return valid;
}

enum tls13_auth_result tls13_authenticate_peer(
    const void *transcript, size_t length, const unsigned char *secret, size_t secret_bytes, const char *name,
    tls13_trust_fn trust, void *context, const struct tls13_roots *roots, unsigned *signature_scheme,
    uint64_t *valid_until)
{
    static const unsigned char types[] = {1, 2, 8, 11, 15, 20};
    if (!transcript || length > TLS13_TRANSCRIPT_MAX || !secret || !name || (!trust && !roots)) {
        return TLS13_AUTH_FORMAT;
    }
    struct bytes in = {transcript, length}, body[sizeof(types)], type, request;
    size_t offsets[sizeof(types)];
    bool ecdsa_p256;
    for (size_t i = 0; i < sizeof(types); ++i) {
        /* An optional CertificateRequest follows EncryptedExtensions. */
        if (i == 3 && in.n && in.p[0] == 13 &&
            (!take(&in, 1, &type) || !vector(&in, 3, &request) ||
             !tls13_certificate_request(request.p, request.n, &ecdsa_p256))) {
            return TLS13_AUTH_FORMAT;
        }
        offsets[i] = length - in.n;
        if (!take(&in, 1, &type) || type.p[0] != types[i] || !vector(&in, 3, &body[i])) { return TLS13_AUTH_FORMAT; }
    }
    struct bytes session, suites, verify = body[4], algorithm, signature;
    struct tls13_certificate chain[TLS13_CERT_CHAIN_MAX];
    size_t count = certificate(body[3], chain);
    struct tls13_server_params server;
    if (in.n || !client_hello(body[0], &session, &suites) || !server_hello(body[1], session, suites, &server) ||
        server.resumed || !extensions(body[2]) || !count || (!roots && count != 1) || !take(&verify, 2, &algorithm) ||
        !vector(&verify, 2, &signature) || verify.n || body[5].n != secret_bytes ||
        secret_bytes != tls13_hash_size(server.suite)) {
        return TLS13_AUTH_FORMAT;
    }

    struct pinned_cert cert;
    enum cert_result result;
    if (roots) {
        const struct x509_trust anchors = {
            .anchors = roots->anchors,
            .count = roots->count,
            .crls = roots->crls,
            .crl_count = roots->crl_count,
            .now = roots->now};
        result = x509_verify_path(chain, count, &anchors, name, X509_SERVER, &cert);
    } else {
        result = pinned_cert_verify(chain[0].der, chain[0].bytes, name, &cert);
    }
    if (result != CERT_OK) { return result == CERT_NAME ? TLS13_AUTH_NAME : TLS13_AUTH_CERTIFICATE; }
    if (!roots && !trust(&cert, context)) { return TLS13_AUTH_TRUST; }
    unsigned char digest[TLS13_HASH_MAX];
    unsigned scheme = u16(algorithm.p);
    tls13_suite_hash(server.suite, transcript, offsets[4], digest);
    if (!certificate_verify_valid(
            &cert, scheme, "TLS 1.3, server CertificateVerify", digest, secret_bytes, signature)) {
        return TLS13_AUTH_SIGNATURE;
    }
    tls13_suite_hash(server.suite, transcript, offsets[5], digest);
    if (!verify_finished(server.suite, secret, digest, body[5])) { return TLS13_AUTH_FINISHED; }
    if (signature_scheme) { *signature_scheme = scheme; }
    if (valid_until) { *valid_until = cert.not_after; }
    return TLS13_AUTH_OK;
}

enum tls13_auth_result tls13_authenticate_client(
    const void *transcript, size_t certificate_at, size_t length, unsigned suite, const struct tls13_roots *clients,
    unsigned char peer[32], size_t *finished)
{
    if (!transcript || certificate_at > length || length > TLS13_TRANSCRIPT_MAX || !clients || !peer || !finished ||
        !tls13_hash_size(suite)) {
        return TLS13_AUTH_FORMAT;
    }
    struct bytes in = {(const unsigned char *)transcript + certificate_at, length - certificate_at}, type, body, verify,
                 algorithm, signature;
    struct tls13_certificate chain[TLS13_CERT_CHAIN_MAX];
    if (!take(&in, 1, &type) || type.p[0] != 11 || !vector(&in, 3, &body)) { return TLS13_AUTH_FORMAT; }
    size_t count = certificate(body, chain), verify_at = length - in.n;
    if (!count) { return TLS13_AUTH_CERTIFICATE; }
    if (!take(&in, 1, &type) || type.p[0] != 15 || !vector(&in, 3, &verify) || !take(&verify, 2, &algorithm) ||
        !vector(&verify, 2, &signature) || verify.n) {
        return TLS13_AUTH_FORMAT;
    }
    *finished = length - in.n;
    const struct x509_trust anchors = {
        .anchors = clients->anchors,
        .count = clients->count,
        .crls = clients->crls,
        .crl_count = clients->crl_count,
        .now = clients->now};
    struct pinned_cert cert;
    if (x509_verify_path(chain, count, &anchors, NULL, X509_CLIENT, &cert) != CERT_OK) {
        return TLS13_AUTH_CERTIFICATE;
    }
    unsigned char digest[TLS13_HASH_MAX];
    tls13_suite_hash(suite, transcript, verify_at, digest);
    if (!certificate_verify_valid(
            &cert, u16(algorithm.p), "TLS 1.3, client CertificateVerify", digest, tls13_hash_size(suite), signature)) {
        return TLS13_AUTH_SIGNATURE;
    }
    memcpy(peer, cert.digest, 32);
    return TLS13_AUTH_OK;
}

enum tls13_auth_result tls13_authenticate(
    const void *transcript, size_t bytes, const unsigned char secret[32], const char *name, tls13_trust_fn trust,
    void *ctx)
{ return tls13_authenticate_peer(transcript, bytes, secret, 32, name, trust, ctx, NULL, NULL, NULL); }

enum tls13_auth_result tls13_authenticate_chain(
    const void *transcript, size_t bytes, const unsigned char secret[32], const char *name,
    const struct tls13_roots *roots)
{ return tls13_authenticate_peer(transcript, bytes, secret, 32, name, NULL, NULL, roots, NULL, NULL); }
