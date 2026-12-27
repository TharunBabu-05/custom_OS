#include "pinned_cert.h"
#include "trust_time.h"
#include "ecdsa.h"
#include "crypto.h"
#include "p256.h"
#include "sigverify.h"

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

/* RFC 5280 path validation (task 590). The presented chain is ordered leaf
 * first; the last certificate is signed by, or is, one of the anchors.
 * Unknown non-critical extensions are ignored and unknown critical ones are
 * refused. Name constraints are applied to the leaf's DNS names, the only
 * names this verifier authenticates. */
enum { SIG_ECDSA = 1, SIG_RSA, SIG_RSA_PSS, SIG_ED25519 };
struct sig_alg {
    unsigned kind;
    enum sig_hash hash;
    size_t salt;
};
struct chain_cert {
    struct pinned_cert public;
    struct der issuer, subject, signature, tbs, serial, names, permitted, excluded;
    struct sig_alg alg;
    unsigned path_limit;
    bool ca, key_usage, cert_sign, crl_sign, digital_signature, has_eku, server_auth, client_auth;
};

static const unsigned char OID_ECDSA[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 4, 3},
                           OID_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1},
                           OID_SHA2[] = {0x60, 0x86, 0x48, 1, 0x65, 3, 4, 2}, OID_ED25519[] = {0x2b, 0x65, 0x70},
                           OID_EC_KEY[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 2, 1},
                           OID_P256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 3, 1, 7}, OID_P384[] = {0x2b, 0x81, 4, 0, 0x22},
                           OID_KP[] = {0x2b, 6, 1, 5, 5, 7, 3}, OID_ANY_EKU[] = {0x55, 0x1d, 0x25, 0};

/* OID = prefix followed by one final arc byte */
static bool oid_arc(struct der oid, const unsigned char *prefix, size_t n, unsigned *arc)
{
    if (oid.n != n + 1 || !crypto_equal(oid.p, prefix, n)) { return false; }
    *arc = oid.p[n];
    return true;
}
static bool no_parameters(struct der rest)
{
    struct der null;
    return !rest.n || (single(rest, 5, &null) && !null.n);
}
static bool hash_algorithm(struct der in, enum sig_hash *out)
{
    struct der oid;
    unsigned arc;
    if (!take(&in, 6, &oid) || !oid_arc(oid, OID_SHA2, sizeof(OID_SHA2), &arc) || !no_parameters(in)) { return false; }
    *out = arc == 1 ? SIG_SHA256 : arc == 2 ? SIG_SHA384 : arc == 3 ? SIG_SHA512 : (enum sig_hash)0;
    return *out;
}
/* RSASSA-PSS-params with SHA-2, MGF1 over the same hash and trailer 1 */
static bool pss_parameters(struct der in, struct sig_alg *out)
{
    static const unsigned char mgf1[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 8};
    struct der params, field, inner, oid, value;
    enum sig_hash mask;
    if (!single(in, 0x30, &params) || !take(&params, 0xa0, &field) || !single(field, 0x30, &inner) ||
        !hash_algorithm(inner, &out->hash) || !take(&params, 0xa1, &field) || !single(field, 0x30, &inner) ||
        !take(&inner, 6, &oid) || !exact(oid, mgf1, sizeof(mgf1)) || !single(inner, 0x30, &inner) ||
        !hash_algorithm(inner, &mask) || mask != out->hash) {
        return false;
    }
    out->salt = 20;
    if (params.n && params.p[0] == 0xa2) {
        if (!take(&params, 0xa2, &field) || !single(field, 2, &value) || !positive(value, 2)) { return false; }
        out->salt = 0;
        for (size_t i = 0; i < value.n; ++i) { out->salt = (out->salt << 8) | value.p[i]; }
    }
    if (params.n) {
        if (!take(&params, 0xa3, &field) || !single(field, 2, &value) || value.n != 1 || value.p[0] != 1) {
            return false;
        }
    }
    return !params.n && out->salt <= RSA_MAX_BYTES;
}
static bool signature_algorithm(struct der in, struct sig_alg *out)
{
    struct der oid;
    unsigned arc;
    *out = (struct sig_alg){0};
    if (!take(&in, 6, &oid)) { return false; }
    if (oid_arc(oid, OID_ECDSA, sizeof(OID_ECDSA), &arc)) {
        out->kind = SIG_ECDSA;
        out->hash = arc == 2 ? SIG_SHA256 : arc == 3 ? SIG_SHA384 : arc == 4 ? SIG_SHA512 : (enum sig_hash)0;
        return out->hash && !in.n;
    }
    if (oid_arc(oid, OID_RSA, sizeof(OID_RSA), &arc)) {
        if (arc == 10) {
            out->kind = SIG_RSA_PSS;
            return pss_parameters(in, out);
        }
        out->kind = SIG_RSA;
        out->hash = arc == 11 ? SIG_SHA256 : arc == 12 ? SIG_SHA384 : arc == 13 ? SIG_SHA512 : (enum sig_hash)0;
        return out->hash && no_parameters(in);
    }
    out->kind = SIG_ED25519;
    return exact(oid, OID_ED25519, sizeof(OID_ED25519)) && !in.n;
}

static bool public_key(struct der spki, struct pinned_cert *out)
{
    static const unsigned char rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 1};
    struct der algorithm, oid, curve, key;
    if (!take(&spki, 0x30, &algorithm) || !single(spki, 3, &key) || key.n < 2 || key.p[0] ||
        !take(&algorithm, 6, &oid)) {
        return false;
    }
    ++key.p;
    --key.n;
    if (exact(oid, OID_EC_KEY, sizeof(OID_EC_KEY))) {
        if (!single(algorithm, 6, &curve)) { return false; }
        if (exact(curve, OID_P256, sizeof(OID_P256)) && key.n == 65 && key.p[0] == 4 && p256_point_valid(key.p + 1)) {
            out->key_type = CERT_KEY_P256;
        } else if (exact(curve, OID_P384, sizeof(OID_P384)) && key.n == 97 && key.p[0] == 4 &&
                   p384_point_valid(key.p + 1)) {
            out->key_type = CERT_KEY_P384;
        } else {
            return false;
        }
        for (size_t i = 0; i + 1 < key.n; ++i) { out->key[i] = key.p[1 + i]; }
        return true;
    }
    if (exact(oid, OID_ED25519, sizeof(OID_ED25519))) {
        if (algorithm.n || key.n != 32) { return false; }
        for (unsigned i = 0; i < 32; ++i) { out->key[i] = key.p[i]; }
        out->key_type = CERT_KEY_ED25519;
        return true;
    }
    struct der modulus, exponent;
    if (!exact(oid, rsa, sizeof(rsa)) || !no_parameters(algorithm) || !single(key, 0x30, &key) ||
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
    out->key_type = CERT_KEY_RSA;
    return true;
}

/* any one TLV, for SEQUENCE OF entries whose types vary */
static bool take_any(struct der *in, unsigned *tag, struct der *out)
{
    if (!in->n) { return false; }
    *tag = in->p[0];
    return (*tag & 31) != 31 && take(in, *tag, out);
}
/* A name-constraint dNSName base: empty, NAME or .NAME */
static bool constraint_base(struct der base)
{ return !base.n || dns(base.p[0] == '.' ? (struct der){base.p + 1, base.n - 1} : base); }
static struct der tail(struct der name, size_t bytes) { return (struct der){name.p + name.n - bytes, bytes}; }
static bool wildcard(struct der name) { return name.n > 2 && name.p[0] == '*' && name.p[1] == '.'; }
/* name is base or a name below it */
static bool suffix_of(struct der name, struct der base)
{
    return names_match(name, base) ||
        (name.n > base.n + 1 && name.p[name.n - base.n - 1] == '.' && names_match(tail(name, base.n), base));
}
/* RFC 5280 4.2.1.10: adding labels on the left satisfies NAME; .NAME
 * covers only the names below NAME. */
static bool name_within(struct der name, struct der base)
{
    if (!base.n) { return true; }
    if (base.p[0] == '.') { return name.n > base.n && names_match(tail(name, base.n), base); }
    return suffix_of(name, base);
}
/* every name a SAN entry stands for lies within base */
static bool within(struct der name, struct der base)
{
    if (!wildcard(name)) { return name_within(name, base); }
    struct der parent = {name.p + 2, name.n - 2};
    if (base.n && base.p[0] == '.' && names_match(parent, (struct der){base.p + 1, base.n - 1})) { return true; }
    return name_within(parent, base);
}
/* some name a SAN entry stands for lies within base */
static bool overlaps(struct der name, struct der base)
{
    if (within(name, base)) { return true; }
    if (!wildcard(name)) { return false; }
    struct der parent = {name.p + 2, name.n - 2};
    struct der trimmed = base.n && base.p[0] == '.' ? (struct der){base.p + 1, base.n - 1} : base;
    return trimmed.n > parent.n + 1 && suffix_of(trimmed, parent);
}

static bool subtrees(struct der list)
{
    struct der subtree, base, value;
    unsigned tag;
    if (!list.n) { return false; }
    while (list.n) {
        if (!take(&list, 0x30, &subtree) || !take_any(&subtree, &tag, &base)) { return false; }
        if (tag == 0x82 && !constraint_base(base)) { return false; }
        if (subtree.n && subtree.p[0] == 0x80) {
            if (!take(&subtree, 0x80, &value) || value.n != 1 || value.p[0]) { return false; }
        }
        if (subtree.n) { return false; } /* maximum is not used in this profile */
    }
    return true;
}

static bool cert_extensions(struct der set, struct chain_cert *cert)
{
    struct der rest;
    uint64_t seen = 0;
    if (!single(set, 0x30, &rest)) { return false; }
    cert->path_limit = ~0u;
    while (rest.n) {
        struct der extension, oid, value, body, item, critical;
        if (!take(&rest, 0x30, &extension) || !take(&extension, 6, &oid)) { return false; }
        bool is_critical = false;
        if (extension.n && extension.p[0] == 1) {
            if (!take(&extension, 1, &critical) || critical.n != 1 || (critical.p[0] && critical.p[0] != 255)) {
                return false;
            }
            is_critical = critical.p[0] == 255;
        }
        if (!single(extension, 4, &body)) { return false; }
        if (oid.n != 3 || oid.p[0] != 0x55 || oid.p[1] != 0x1d || oid.p[2] > 63) {
            /* Authority information access, SCTs and the rest are not needed offline. */
            if (is_critical) { return false; }
            continue;
        }
        unsigned type = oid.p[2];
        if (seen & (1ULL << type)) { return false; }
        seen |= 1ULL << type;
        unsigned tag;
        switch (type) {
            case 14: /* subject key identifier */
            case 35: /* authority key identifier */
            case 31: /* CRL distribution points: CRLs are supplied locally */
            case 18: /* issuer alternative name */
                if (is_critical && type != 18) { return false; }
                break;
            case 15: /* key usage */
                if (!single(body, 3, &value) || value.n < 2 || value.n > 3 || value.p[0] > 7 ||
                    (value.p[value.n - 1] & ((1u << value.p[0]) - 1))) {
                    return false;
                }
                cert->key_usage = true;
                cert->digital_signature = value.p[1] & 0x80;
                cert->cert_sign = value.p[1] & 0x04;
                cert->crl_sign = value.p[1] & 0x02;
                break;
            case 17: /* subject alternative name */
                if (!single(body, 0x30, &value) || !value.n) { return false; }
                cert->names = value;
                while (value.n) {
                    if (!take_any(&value, &tag, &item) || (tag == 0x82 && !dns_pattern(item))) { return false; }
                }
                break;
            case 19: /* basic constraints */
                if (!single(body, 0x30, &value)) { return false; }
                if (value.n && value.p[0] == 1) {
                    if (!take(&value, 1, &item) || item.n != 1 || (item.p[0] && item.p[0] != 255)) { return false; }
                    cert->ca = item.p[0] == 255;
                }
                if (value.n) {
                    if (!cert->ca || !single(value, 2, &item) || item.n != 1 || item.p[0] & 128) { return false; }
                    cert->path_limit = item.p[0];
                }
                break;
            case 30: /* name constraints */
                if (!single(body, 0x30, &value) || !value.n) { return false; }
                if (value.p[0] == 0xa0 && (!take(&value, 0xa0, &cert->permitted) || !subtrees(cert->permitted))) {
                    return false;
                }
                if (value.n && (!single(value, 0xa1, &cert->excluded) || !subtrees(cert->excluded))) { return false; }
                break;
            case 37: /* extended key usage */
                if (!single(body, 0x30, &value) || !value.n) { return false; }
                cert->has_eku = true;
                while (value.n) {
                    unsigned arc;
                    if (!take(&value, 6, &item)) { return false; }
                    bool any = exact(item, OID_ANY_EKU, sizeof(OID_ANY_EKU));
                    cert->server_auth |= any || (oid_arc(item, OID_KP, sizeof(OID_KP), &arc) && arc == 1);
                    cert->client_auth |= any || (oid_arc(item, OID_KP, sizeof(OID_KP), &arc) && arc == 2);
                }
                break;
            default: /* policies and the rest: no policy processing here */
                if (is_critical) { return false; }
        }
    }
    return true;
}

static enum cert_result parse_cert(const struct tls13_certificate *item, uint64_t now, struct chain_cert *out)
{
    const unsigned char version[] = {2, 1, 2};
    struct der in = {item->der, item->bytes}, tbs, outer, inner, sig, validity, spki, extensions;
    *out = (struct chain_cert){0};
    if (!in.p || !in.n || in.n > PINNED_CERT_MAX || !single(in, 0x30, &in)) { return CERT_FORMAT; }
    const unsigned char *signed_bytes = in.p;
    if (!take(&in, 0x30, &tbs)) { return CERT_FORMAT; }
    out->tbs = (struct der){signed_bytes, (size_t)(in.p - signed_bytes)};
    if (!take(&in, 0x30, &outer) || !signature_algorithm(outer, &out->alg) || !single(in, 3, &sig) || sig.n < 2 ||
        *sig.p || !take(&tbs, 0xa0, &inner) || !exact(inner, version, sizeof(version)) ||
        !take(&tbs, 2, &out->serial) || !positive(out->serial, 20) || !take(&tbs, 0x30, &inner) ||
        !exact(inner, outer.p, outer.n) || !take(&tbs, 0x30, &out->issuer) || !out->issuer.n ||
        !take(&tbs, 0x30, &validity) || !time_value(&validity, &out->public.not_before) ||
        !time_value(&validity, &out->public.not_after) || validity.n ||
        out->public.not_before > out->public.not_after || !take(&tbs, 0x30, &out->subject) ||
        !take(&tbs, 0x30, &spki) || !public_key(spki, &out->public)) {
        return CERT_FORMAT;
    }
    /* issuerUniqueID and subjectUniqueID are not supported */
    if (!single(tbs, 0xa3, &extensions) || !cert_extensions(extensions, out)) { return CERT_FORMAT; }
    digest(item->der, item->bytes, out->public.digest);
    out->signature = (struct der){sig.p + 1, sig.n - 1};
    return utc_validity_contains(out->public.not_before, out->public.not_after, now) ? CERT_OK : CERT_EXPIRED;
}

/* signed data under an issuer key with a certificate's or CRL's algorithm */
static bool signature_valid(const struct pinned_cert *key, struct sig_alg alg, struct der data, struct der signature)
{
    unsigned char hash[64], r[48], s[48];
    if (alg.kind == SIG_ED25519) {
        return key->key_type == CERT_KEY_ED25519 && signature.n == 64 &&
            ed25519_verify(key->key, data.p, data.n, signature.p);
    }
    sig_digest(alg.hash, data.p, data.n, hash);
    if (alg.kind == SIG_ECDSA) {
        if (key->key_type == CERT_KEY_P256) {
            return ecdsa_decode_der(signature.p, signature.n, 32, r, s) && ecdsa_p256_verify(key->key, hash, r, s);
        }
        return key->key_type == CERT_KEY_P384 && ecdsa_decode_der(signature.p, signature.n, 48, r, s) &&
            ecdsa_p384_verify(key->key, hash, (size_t)alg.hash, r, s);
    }
    return key->key_type == CERT_KEY_RSA &&
        rsa_verify_digest(&key->rsa, alg.hash, hash, signature.p, signature.n, alg.kind == SIG_RSA_PSS, alg.salt);
}

static bool signed_by(const struct chain_cert *child, const struct chain_cert *issuer)
{
    return exact(child->issuer, issuer->subject.p, issuer->subject.n) &&
        signature_valid(&issuer->public, child->alg, child->tbs, child->signature);
}

/* A CA in the path: cA, keyCertSign, path length and purpose */
static bool ca_allowed(const struct chain_cert *ca, unsigned below, enum x509_purpose purpose)
{
    return ca->ca && (!ca->key_usage || ca->cert_sign) && below <= ca->path_limit &&
        (!ca->has_eku || (purpose == X509_CLIENT ? ca->client_auth : ca->server_auth));
}

/* the leaf's DNS names against one CA's name constraints */
static bool constraints_allow(const struct chain_cert *ca, struct der names)
{
    struct der name;
    unsigned tag;
    while (names.n) {
        if (!take_any(&names, &tag, &name)) { return false; }
        if (tag != 0x82) { continue; }
        bool limited = false, permitted = false;
        for (struct der list = ca->permitted; list.n && !permitted;) {
            struct der subtree, base;
            unsigned kind;
            if (!take(&list, 0x30, &subtree) || !take_any(&subtree, &kind, &base)) { return false; }
            if (kind != 0x82) { continue; }
            limited = true;
            permitted = within(name, base);
        }
        if (limited && !permitted) { return false; }
        for (struct der list = ca->excluded; list.n;) {
            struct der subtree, base;
            unsigned kind;
            if (!take(&list, 0x30, &subtree) || !take_any(&subtree, &kind, &base)) { return false; }
            if (kind == 0x82 && overlaps(name, base)) { return false; }
        }
    }
    return true;
}

/* CRL revocation of child, issued by issuer (RFC 5280 section 5) */
static enum cert_result crl_status(
    const struct chain_cert *child, const struct chain_cert *issuer, const struct tls13_certificate *crls,
    size_t crl_count, uint64_t now)
{
    enum cert_result status = CERT_OK;
    for (size_t i = 0; i < crl_count; ++i) {
        struct der in = {crls[i].der, crls[i].bytes}, list, tbs, alg, outer, sig, name, value, entries, entry;
        struct sig_alg algorithm;
        uint64_t this_update, next_update;
        if (!in.p || !single(in, 0x30, &list)) { continue; }
        const unsigned char *signed_bytes = list.p;
        if (!take(&list, 0x30, &tbs)) { continue; }
        struct der signed_data = {signed_bytes, (size_t)(list.p - signed_bytes)};
        if (!take(&list, 0x30, &outer) || !signature_algorithm(outer, &algorithm) || !single(list, 3, &sig) ||
            sig.n < 2 || *sig.p) {
            continue;
        }
        if (tbs.n && tbs.p[0] == 2 && (!take(&tbs, 2, &value) || value.n != 1 || value.p[0] != 1)) { continue; }
        if (!take(&tbs, 0x30, &alg) || !exact(alg, outer.p, outer.n) || !take(&tbs, 0x30, &name) ||
            !exact(name, child->issuer.p, child->issuer.n)) {
            continue;
        }
        /* An issuer whose key usage omits cRLSign cannot sign CRLs. */
        if ((issuer->key_usage && !issuer->crl_sign) ||
            !signature_valid(&issuer->public, algorithm, signed_data, (struct der){sig.p + 1, sig.n - 1})) {
            continue;
        }
        if (!time_value(&tbs, &this_update) || !tbs.n || !time_value(&tbs, &next_update) || next_update < this_update) {
            return CERT_REVOKED;
        }
        /* A current CRL from this issuer is required once one is supplied. */
        if (now < this_update || now > next_update) {
            status = CERT_REVOKED;
            continue;
        }
        if (tbs.n && tbs.p[0] == 0x30) {
            if (!take(&tbs, 0x30, &entries)) { return CERT_REVOKED; }
            while (entries.n) {
                struct der serial, extensions;
                uint64_t when;
                if (!take(&entries, 0x30, &entry) || !take(&entry, 2, &serial) || !time_value(&entry, &when) ||
                    (entry.n && !single(entry, 0x30, &extensions))) {
                    return CERT_REVOKED;
                }
                if (exact(serial, child->serial.p, child->serial.n)) { return CERT_REVOKED; }
            }
        }
        /* Delta, indirect and partitioned CRLs are critical extensions here. */
        if (tbs.n) {
            struct der set, ext, oid, critical;
            if (!single(tbs, 0xa0, &set) || !single(set, 0x30, &set)) { return CERT_REVOKED; }
            while (set.n) {
                if (!take(&set, 0x30, &ext) || !take(&ext, 6, &oid)) { return CERT_REVOKED; }
                if (ext.n && ext.p[0] == 1 && take(&ext, 1, &critical) && critical.n == 1 && critical.p[0]) {
                    return CERT_REVOKED;
                }
            }
        }
        return CERT_OK;
    }
    return status;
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
        if (parse_cert(&item, now, &anchor) != CERT_OK || !anchor.ca || !signed_by(&anchor, &anchor)) { return 0; }
        roots[count++] = item;
        at += size;
    }
    return count;
}

enum cert_result x509_verify_path(
    const struct tls13_certificate *chain, size_t count, const struct x509_trust *trust, const char *host,
    enum x509_purpose purpose, struct pinned_cert *out)
{
    if (!chain || !count || count > TLS13_CERT_CHAIN_MAX || !trust || !trust->anchors || !trust->count ||
        trust->count > TLS13_CERT_CHAIN_MAX || (trust->crl_count && !trust->crls) || !out ||
        trust->now < UTC_FIRST_SET || (purpose == X509_SERVER && !host)) {
        return CERT_FORMAT;
    }
    struct der name = {0};
    if (host) {
        size_t bytes = 0;
        while (bytes <= 253 && host[bytes]) { ++bytes; }
        name = (struct der){(const unsigned char *)host, bytes};
        if (!dns(name)) { return CERT_NAME; }
    }
    struct chain_cert path[TLS13_CERT_CHAIN_MAX + 1];
    enum cert_result status = CERT_OK;
    for (size_t i = 0; i < count; ++i) {
        enum cert_result parsed = parse_cert(&chain[i], trust->now, &path[i]);
        if (parsed == CERT_FORMAT) { return CERT_FORMAT; }
        if (parsed != CERT_OK) { status = parsed; }
    }
    const struct chain_cert *leaf = &path[0];
    /* The leaf: an end entity able to sign for this purpose. */
    if (leaf->ca || (leaf->key_usage && (!leaf->digital_signature || leaf->cert_sign)) ||
        (leaf->has_eku && !(purpose == X509_CLIENT ? leaf->client_auth : leaf->server_auth))) {
        return CERT_CONSTRAINT;
    }
    if (host) {
        bool matches = false;
        struct der names = leaf->names, item;
        unsigned tag;
        while (names.n && take_any(&names, &tag, &item)) { matches |= tag == 0x82 && san_match(item, name); }
        if (!matches) { return CERT_NAME; }
    }
    for (size_t i = 1; i < count; ++i) {
        if (!signed_by(&path[i - 1], &path[i])) { return CERT_SIGNATURE; }
        if (!ca_allowed(&path[i], (unsigned)i - 1, purpose)) { return CERT_CONSTRAINT; }
    }
    size_t length = 0;
    for (size_t i = 0; i < trust->count && !length; ++i) {
        struct chain_cert anchor;
        if (parse_cert(&trust->anchors[i], trust->now, &anchor) == CERT_FORMAT || !anchor.ca ||
            !signed_by(&anchor, &anchor)) {
            continue;
        }
        if (count > 1 && crypto_equal(path[count - 1].public.digest, anchor.public.digest, 32)) {
            length = count;
        } else if (signed_by(&path[count - 1], &anchor)) {
            if (!ca_allowed(&anchor, (unsigned)count - 1, purpose)) { return CERT_CONSTRAINT; }
            if (!utc_validity_contains(anchor.public.not_before, anchor.public.not_after, trust->now)) {
                status = CERT_EXPIRED;
            }
            path[count] = anchor;
            length = count + 1;
        }
    }
    if (!length) { return CERT_SIGNATURE; }
    if (status != CERT_OK) { return status; }
    for (size_t i = 1; i < length; ++i) {
        if (!constraints_allow(&path[i], leaf->names)) { return CERT_CONSTRAINT; }
    }
    for (size_t i = 0; i + 1 < length; ++i) {
        enum cert_result revoked = crl_status(&path[i], &path[i + 1], trust->crls, trust->crl_count, trust->now);
        if (revoked != CERT_OK) { return revoked; }
    }
    struct pinned_cert result = leaf->public;
    for (size_t i = 1; i < length; ++i) {
        if (path[i].public.not_after < result.not_after) { result.not_after = path[i].public.not_after; }
    }
    *out = result;
    return CERT_OK;
}

enum cert_result x509_verify_chain(
    const struct tls13_certificate *chain, size_t count, const struct tls13_certificate *roots, size_t roots_count,
    const char *host, uint64_t now, struct pinned_cert *out)
{
    const struct x509_trust trust = {.anchors = roots, .count = roots_count, .now = now};
    return host ? x509_verify_path(chain, count, &trust, host, X509_SERVER, out) : CERT_FORMAT;
}
