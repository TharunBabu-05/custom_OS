#include "pinned_cert.h"
#include "trust_time.h"
#include "ecdsa.h"
#include "crypto.h"
#include "p256.h"

struct der {
    const unsigned char *p;
    size_t n;
};
static bool take(struct der *in, unsigned tag, struct der *out)
{
    if (in->n < 2 || in->p[0] != tag) { return false; }
    const unsigned char *p = in->p;
    size_t at = 2, n = p[1];
    if (n & 128) {
        unsigned count = (unsigned)n & 127;
        if (!count || count > 2 || in->n < 2 + count || !p[2]) { return false; }
        n = 0;
        for (unsigned i = 0; i < count; ++i) { n = (n << 8) | p[at++]; }
        if (n < 128) { return false; }
    }
    if (n > in->n - at) { return false; }
    *out = (struct der){p + at, n};
    in->p += at + n;
    in->n -= at + n;
    return true;
}
static bool exact(struct der in, const unsigned char *p, size_t n) { return in.n == n && crypto_equal(in.p, p, n); }
static bool single(struct der in, unsigned tag, struct der *out) { return take(&in, tag, out) && !in.n; }
static bool positive(struct der in, size_t max)
{
    if (!in.n || in.p[0] & 128 || (in.p[0] == 0 && (in.n == 1 || !(in.p[1] & 128)))) { return false; }
    return in.n - (in.p[0] == 0) <= max;
}
static bool scalar(struct der *in, unsigned char out[32])
{
    struct der value;
    if (!take(in, 2, &value) || !positive(value, 32)) { return false; }
    if (!value.p[0]) {
        ++value.p;
        --value.n;
    }
    for (unsigned i = 0; i < 32; ++i) { out[i] = i < 32 - value.n ? 0 : value.p[i - (32 - value.n)]; }
    return true;
}
bool ecdsa_p256_decode_der(const void *bytes, size_t length, unsigned char r[32], unsigned char s[32])
{
    struct der sequence;
    return bytes && single((struct der){bytes, length}, 0x30, &sequence) && scalar(&sequence, r) &&
        scalar(&sequence, s) && !sequence.n;
}
static bool time_value(struct der *in, uint64_t *out)
{
    struct der value;
    char text[UTC_TEXT_BYTES];
    unsigned at = 0, off = 0;
    if (take(in, 0x17, &value)) {
        if (value.n != 13) { return false; }
        bool twentieth = value.p[0] >= '5';
        text[at++] = twentieth ? '1' : '2';
        text[at++] = twentieth ? '9' : '0';
    } else if (!take(in, 0x18, &value) || value.n != 15) {
        return false;
    } else if (value.p[0] < '2' || (value.p[0] == '2' && value.p[1] == '0' && value.p[2] < '5')) {
        return false;
    }
    while (at < 4) { text[at++] = (char)value.p[off++]; }
    const char separators[] = {'-', '-', 'T', ':', ':'};
    for (unsigned i = 0; i < sizeof(separators); ++i) {
        text[at++] = separators[i];
        text[at++] = (char)value.p[off++];
        text[at++] = (char)value.p[off++];
    }
    text[at++] = (char)value.p[off];
    text[at] = 0;
    return utc_parse(text, out);
}
static unsigned char lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 32) : c; }
static bool dns(struct der name)
{
    if (!name.n || name.n > 253) { return false; }
    unsigned label = 0;
    for (size_t i = 0; i < name.n; ++i) {
        unsigned c = lower(name.p[i]);
        if (c == '.') {
            if (!label || name.p[i - 1] == '-') { return false; }
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c == '-' && label)) || ++label > 63) {
            return false;
        }
    }
    return label && name.p[name.n - 1] != '-';
}
static bool names_match(struct der a, struct der b)
{
    if (a.n != b.n) { return false; }
    for (size_t i = 0; i < a.n; ++i) {
        if (lower(a.p[i]) != lower(b.p[i])) { return false; }
    }
    return true;
}
/* Only a complete leftmost label may be wildcarded. Require two
 * remaining DNS labels and match exactly one nonempty host label. */
static bool dns_pattern(struct der pattern)
{
    if (dns(pattern)) { return true; }
    if (pattern.n < 5 || pattern.n > 253 || pattern.p[0] != '*' || pattern.p[1] != '.') { return false; }
    struct der suffix = {pattern.p + 2, pattern.n - 2};
    if (!dns(suffix)) { return false; }
    for (size_t i = 0; i < suffix.n; ++i) {
        if (suffix.p[i] == '.') { return true; }
    }
    return false;
}
static bool san_match(struct der pattern, struct der host)
{
    if (!dns_pattern(pattern) || !dns(host)) { return false; }
    if (pattern.p[0] != '*') { return names_match(pattern, host); }
    size_t label = 0;
    while (label < host.n && host.p[label] != '.') { ++label; }
    if (!label || label == host.n) { return false; }
    /* Do not wildcard-match an internationalized A-label. */
    if (label >= 4 && lower(host.p[0]) == 'x' && lower(host.p[1]) == 'n' && host.p[2] == '-' && host.p[3] == '-') {
        return false;
    }
    return names_match(
        (struct der){pattern.p + 2, pattern.n - 2}, (struct der){host.p + label + 1, host.n - label - 1});
}
bool cert_dns_match(const void *pattern, size_t pattern_bytes, const void *host, size_t host_bytes)
{ return pattern && host && san_match((struct der){pattern, pattern_bytes}, (struct der){host, host_bytes}); }
static bool extensions(struct der in, struct der expected, bool *matches)
{
    static const unsigned char server_auth[] = {6, 8, 0x2b, 6, 1, 5, 5, 7, 3, 1};
    static const unsigned char digital_signature[] = {3, 2, 7, 0x80}, end_entity[] = {0x30, 0};
    if (!single(in, 0x30, &in)) { return false; }
    unsigned seen = 0;
    while (in.n) {
        struct der item, oid, critical, body, sequence;
        if (!take(&in, 0x30, &item) || !take(&item, 6, &oid) || oid.n != 3 || oid.p[0] != 0x55 || oid.p[1] != 0x1d) {
            return false;
        }
        if (take(&item, 1, &critical) && (critical.n != 1 || critical.p[0] != 255)) { return false; }
        if (!single(item, 4, &body)) { return false; }
        unsigned bit;
        switch (oid.p[2]) {
            case 17:
                if (!single(body, 0x30, &sequence) || !sequence.n) { return false; }
                while (sequence.n) {
                    struct der name;
                    if (!take(&sequence, 0x82, &name) || !dns_pattern(name)) { return false; }
                    *matches |= san_match(name, expected);
                }
                bit = 1;
                break;
            case 15:
                if (!exact(body, digital_signature, sizeof(digital_signature))) { return false; }
                bit = 2;
                break;
            case 19:
                if (!exact(body, end_entity, sizeof(end_entity))) { return false; }
                bit = 4;
                break;
            case 37:
                if (!single(body, 0x30, &sequence) || !exact(sequence, server_auth, sizeof(server_auth))) {
                    return false;
                }
                bit = 8;
                break;
            default: return false;
        }
        if (seen & bit) { return false; }
        seen |= bit;
    }
    return seen == 15;
}
static void digest(const void *bytes, size_t n, unsigned char out[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, bytes, n);
    sha256_final(&hash, out);
}
enum cert_result pinned_cert_verify(const void *data, size_t n, const char *name, struct pinned_cert *out)
{
    static const unsigned char version3[] = {2, 1, 2};
    static const unsigned char sig_alg[] = {6, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 4, 3, 2};
    static const unsigned char ec_alg[] = {6, 7,    0x2a, 0x86, 0x48, 0xce, 0x3d, 2, 1, 6,
                                           8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 3,    1, 7};
    if (!data || !n || n > PINNED_CERT_MAX || !name || !out) { return CERT_FORMAT; }
    size_t name_bytes = 0;
    while (name_bytes <= 253 && name[name_bytes]) { ++name_bytes; }
    struct der expected = {(const unsigned char *)name, name_bytes};
    if (!dns(expected)) { return CERT_NAME; }
    struct der cert = {data, n}, tbs, alg, sig, field, issuer, subject, validity, spki, key;
    if (!single(cert, 0x30, &cert)) { return CERT_FORMAT; }
    const unsigned char *signed_bytes = cert.p;
    if (!take(&cert, 0x30, &tbs)) { return CERT_FORMAT; }
    size_t signed_size = (size_t)(cert.p - signed_bytes);
    if (!take(&cert, 0x30, &alg) || !exact(alg, sig_alg, sizeof(sig_alg)) || !single(cert, 3, &sig) || !sig.n ||
        *sig.p) {
        return CERT_FORMAT;
    }
    unsigned char r[32], s[32];
    if (!ecdsa_p256_decode_der(sig.p + 1, sig.n - 1, r, s)) { return CERT_FORMAT; }
    struct pinned_cert result = {0};
    bool matches = false;
    if (!take(&tbs, 0xa0, &field) || !exact(field, version3, sizeof(version3)) || !take(&tbs, 2, &field) ||
        !positive(field, 20) || !take(&tbs, 0x30, &alg) || !exact(alg, sig_alg, sizeof(sig_alg)) ||
        !take(&tbs, 0x30, &issuer) || !issuer.n || !take(&tbs, 0x30, &validity) ||
        !time_value(&validity, &result.not_before) || !time_value(&validity, &result.not_after) || validity.n ||
        result.not_before > result.not_after || !take(&tbs, 0x30, &subject) || !exact(subject, issuer.p, issuer.n) ||
        !take(&tbs, 0x30, &spki) || !take(&spki, 0x30, &alg) || !exact(alg, ec_alg, sizeof(ec_alg)) ||
        !single(spki, 3, &key) || key.n != 66 || key.p[0] != 0 || key.p[1] != 4 || !p256_point_valid(key.p + 2) ||
        !single(tbs, 0xa3, &field) || !extensions(field, expected, &matches)) {
        return CERT_FORMAT;
    }
    if (!matches) { return CERT_NAME; }
    unsigned char hash[32];
    digest(signed_bytes, signed_size, hash);
    if (!ecdsa_p256_verify(key.p + 2, hash, r, s)) { return CERT_SIGNATURE; }
    digest(data, n, result.digest);
    for (unsigned i = 0; i < 64; ++i) { result.key[i] = key.p[2 + i]; }
    *out = result;
    return CERT_OK;
}

enum cert_result
pinned_cert_verify_at(const void *data, size_t n, const char *name, uint64_t now, struct pinned_cert *out)
{
    if (!out || now < UTC_FIRST_SET) { return CERT_FORMAT; }
    struct pinned_cert result;
    enum cert_result status = pinned_cert_verify(data, n, name, &result);
    if (status != CERT_OK) { return status; }
    if (now < result.not_before || now > result.not_after) { return CERT_FORMAT; }
    *out = result;
    return CERT_OK;
}

struct chain_cert {
    struct pinned_cert public;
    struct der issuer, subject, signature;
    unsigned char signed_hash[32];
    enum { SIG_ECDSA_SHA256 = 1, SIG_RSA_SHA256 } sig_type;
    unsigned path_limit;
    bool name_matches;
};

static unsigned signature_type(struct der algorithm)
{
    static const unsigned char ecdsa[] = {6, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 4, 3, 2};
    static const unsigned char rsa[] = {6, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 11, 5, 0};
    if (exact(algorithm, ecdsa, sizeof(ecdsa))) { return SIG_ECDSA_SHA256; }
    if (exact(algorithm, rsa, sizeof(rsa))) { return SIG_RSA_SHA256; }
    return 0;
}

static bool public_key(struct der spki, struct pinned_cert *out)
{
    static const unsigned char ec[] = {6, 7,    0x2a, 0x86, 0x48, 0xce, 0x3d, 2, 1, 6,
                                       8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 3,    1, 7};
    static const unsigned char rsa[] = {6, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 1, 5, 0};
    struct der algorithm, key;
    if (!take(&spki, 0x30, &algorithm) || !single(spki, 3, &key) || key.n < 2 || key.p[0]) { return false; }
    if (exact(algorithm, ec, sizeof(ec))) {
        if (key.n != 66 || key.p[1] != 4 || !p256_point_valid(key.p + 2)) { return false; }
        for (unsigned i = 0; i < 64; ++i) { out->key[i] = key.p[2 + i]; }
        return true;
    }
    struct der modulus, exponent;
    if (!exact(algorithm, rsa, sizeof(rsa)) || !single((struct der){key.p + 1, key.n - 1}, 0x30, &key) ||
        !take(&key, 2, &modulus) || !positive(modulus, RSA_MAX_BYTES) || !single(key, 2, &exponent) ||
        !positive(exponent, 4)) {
        return false;
    }
    /* This RSA profile requires the modulus to fill its highest byte. */
    if (modulus.p[0] || modulus.n < RSA_MIN_BYTES + 1 || !(modulus.p[modulus.n - 1] & 1)) { return false; }
    uint32_t power = 0;
    for (size_t i = 0; i < exponent.n; ++i) { power = (power << 8) | exponent.p[i]; }
    if (power < 3 || !(power & 1)) { return false; }
    out->rsa = (struct rsa_public){modulus.p + 1, modulus.n - 1, power};
    return true;
}

static bool chain_extensions(struct der set, struct der name, bool ca, struct chain_cert *cert)
{
    static const unsigned char server_auth[] = {6, 8, 0x2b, 6, 1, 5, 5, 7, 3, 1};
    struct der rest;
    uint64_t seen = 0;
    bool matches = false;
    if (!single(set, 0x30, &rest)) { return false; }
    cert->path_limit = TLS13_CERT_CHAIN_MAX;
    while (rest.n) {
        struct der extension, oid, value, body, critical;
        if (!take(&rest, 0x30, &extension) || !take(&extension, 6, &oid) || oid.n != 3 || oid.p[0] != 0x55 ||
            oid.p[1] != 0x1d || oid.p[2] > 63) {
            return false;
        }
        unsigned type = oid.p[2];
        uint64_t bit = 1ULL << type;
        if (seen & bit) { return false; }
        seen |= bit;
        bool is_critical = take(&extension, 1, &critical);
        if ((is_critical && (critical.n != 1 || critical.p[0] != 255)) || !single(extension, 4, &body)) {
            return false;
        }
        switch (type) {
            case 14: /* Subject key identifier */
                if (is_critical || !single(body, 4, &value) || !value.n || value.n > 32) { return false; }
                break;
            case 15: /* Key usage */
                if (!single(body, 3, &value) || value.n < 2 || value.n > 3 || value.p[0] > 7 ||
                    (value.p[value.n - 1] & ((1u << value.p[0]) - 1)) ||
                    (ca ? !(value.p[1] & 4) : (value.p[1] & 0x84) != 0x80)) {
                    return false;
                }
                break;
            case 17: /* Subject alternative name */
                if (ca || !single(body, 0x30, &value) || !value.n) { return false; }
                while (value.n) {
                    struct der item;
                    if (!take(&value, 0x82, &item) || !dns_pattern(item)) { return false; }
                    matches |= san_match(item, name);
                }
                break;
            case 19: /* Basic constraints */
                if (!single(body, 0x30, &value)) { return false; }
                if (!ca) {
                    if (value.n) { return false; }
                    break;
                }
                if (!is_critical || !take(&value, 1, &body) || body.n != 1 || *body.p != 255) { return false; }
                if (value.n) {
                    if (!single(value, 2, &body) || body.n != 1 || body.p[0] & 128) { return false; }
                    cert->path_limit = *body.p;
                }
                break;
            case 35: /* Authority key identifier is optional for ordered chains. */
                if (is_critical || !single(body, 0x30, &value) || !single(value, 0x80, &body) || !body.n ||
                    body.n > 32) {
                    return false;
                }
                break;
            case 37:
                if (ca || !single(body, 0x30, &value) || !exact(value, server_auth, sizeof(server_auth))) {
                    return false;
                }
                break;
            default: return false;
        }
    }
    cert->name_matches = matches;
    return (seen & (1u << 15)) && (seen & (1u << 19));
}

static bool
parse_chain_cert(const struct tls13_certificate *item, struct der name, bool ca, uint64_t now, struct chain_cert *out)
{
    const unsigned char version[] = {2, 1, 2};
    struct der in = {item->der, item->bytes}, tbs, alg, sig, serial, validity, spki, extensions;
    *out = (struct chain_cert){0};
    if (!in.p || !in.n || in.n > PINNED_CERT_MAX || !single(in, 0x30, &in)) { return false; }
    const unsigned char *signed_bytes = in.p;
    if (!take(&in, 0x30, &tbs)) { return false; }
    digest(signed_bytes, (size_t)(in.p - signed_bytes), out->signed_hash);
    if (!take(&in, 0x30, &alg) || !(out->sig_type = signature_type(alg)) || !single(in, 3, &sig) || sig.n < 2 ||
        *sig.p || !take(&tbs, 0xa0, &alg) || !exact(alg, version, sizeof(version)) || !take(&tbs, 2, &serial) ||
        !positive(serial, 20) || !take(&tbs, 0x30, &alg) || signature_type(alg) != out->sig_type ||
        !take(&tbs, 0x30, &out->issuer) || !out->issuer.n || !take(&tbs, 0x30, &validity) ||
        !time_value(&validity, &out->public.not_before) || !time_value(&validity, &out->public.not_after) ||
        validity.n || !utc_validity_contains(out->public.not_before, out->public.not_after, now) ||
        !take(&tbs, 0x30, &out->subject) || !out->subject.n || !take(&tbs, 0x30, &spki) ||
        !public_key(spki, &out->public) || !single(tbs, 0xa3, &extensions) ||
        !chain_extensions(extensions, name, ca, out)) {
        return false;
    }
    digest(item->der, item->bytes, out->public.digest);
    out->signature = (struct der){sig.p + 1, sig.n - 1};
    return true;
}

static bool signed_by(const struct chain_cert *child, const struct chain_cert *issuer, unsigned below)
{
    if (below > issuer->path_limit || !exact(child->issuer, issuer->subject.p, issuer->subject.n)) { return false; }
    struct der sig = child->signature;
    if (child->sig_type == SIG_RSA_SHA256) {
        return rsa_sha256_verify(&issuer->public.rsa, child->signed_hash, sig.p, sig.n, false);
    }
    unsigned char r[32], s[32];
    return !issuer->public.rsa.bytes && ecdsa_p256_decode_der(sig.p, sig.n, r, s) &&
        ecdsa_p256_verify(issuer->public.key, child->signed_hash, r, s);
}

size_t
x509_read_bundle(const void *data, size_t bytes, uint64_t now, struct tls13_certificate roots[TLS13_CERT_CHAIN_MAX])
{
    static const unsigned char version[] = {'O', 'U', 'R', 'O', 'S', 'C', 'A', 1};
    const unsigned char *p = data;
    unsigned char sum[32];
    if (!p || !roots || bytes <= sizeof(version) + sizeof(sum) || bytes > TLS13_BUNDLE_MAX ||
        !crypto_equal(p, version, sizeof(version)) || now < UTC_FIRST_SET) {
        return 0;
    }
    bytes -= sizeof(sum);
    digest(p, bytes, sum);
    if (!crypto_equal(sum, p + bytes, sizeof(sum))) { return 0; }
    size_t count = 0;
    for (size_t at = sizeof(version); at < bytes;) {
        if (bytes - at < 2 || count == TLS13_CERT_CHAIN_MAX) { return 0; }
        size_t size = ((size_t)p[at] << 8) | p[at + 1];
        at += 2;
        if (!size || size > bytes - at) { return 0; }
        struct tls13_certificate item = {p + at, size};
        struct chain_cert anchor;
        if (!parse_chain_cert(&item, (struct der){0}, true, now, &anchor) || !signed_by(&anchor, &anchor, 0)) {
            return 0;
        }
        roots[count++] = item;
        at += size;
    }
    return count;
}

enum cert_result x509_verify_chain(
    const struct tls13_certificate *chain, size_t count, const struct tls13_certificate *roots, size_t roots_count,
    const char *host, uint64_t now, struct pinned_cert *out)
{
    if (!chain || !count || count > TLS13_CERT_CHAIN_MAX || !roots || !roots_count ||
        roots_count > TLS13_CERT_CHAIN_MAX || !host || !out || now < UTC_FIRST_SET) {
        return CERT_FORMAT;
    }
    size_t bytes = 0;
    while (bytes <= 253 && host[bytes]) { ++bytes; }
    const struct der name = {(const unsigned char *)host, bytes};
    if (!dns(name)) { return CERT_NAME; }
    struct chain_cert child, issuer;
    if (!parse_chain_cert(&chain[0], name, false, now, &child)) { return CERT_FORMAT; }
    struct pinned_cert leaf = child.public;
    bool name_matches = child.name_matches;
    for (unsigned i = 1; i < count; ++i) {
        if (!parse_chain_cert(&chain[i], name, true, now, &issuer) || !signed_by(&child, &issuer, i - 1)) {
            return CERT_SIGNATURE;
        }
        if (issuer.public.not_after < leaf.not_after) { leaf.not_after = issuer.public.not_after; }
        child = issuer;
    }
    for (unsigned i = 0; i < roots_count; ++i) {
        if (!parse_chain_cert(&roots[i], name, true, now, &issuer) || !signed_by(&issuer, &issuer, 0)) { continue; }
        bool same_anchor = count > 1 && crypto_equal(child.public.digest, issuer.public.digest, 32);
        if (same_anchor || signed_by(&child, &issuer, (unsigned)count - 1)) {
            if (!name_matches) { return CERT_NAME; }
            if (issuer.public.not_after < leaf.not_after) { leaf.not_after = issuer.public.not_after; }
            *out = leaf;
            return CERT_OK;
        }
    }
    return CERT_SIGNATURE;
}
