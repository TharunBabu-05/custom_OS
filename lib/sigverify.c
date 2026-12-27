/* ECDSA P-384, Ed25519 and RSA with SHA-384/512 verification (task 590).
 * Field elements are little-endian 32-bit limbs in Montgomery form, so one
 * multiply serves every modulus here (P-384 p and n, 2^255-19 and the
 * Ed25519 group order). Inputs are public: nothing here is constant time. */
#include "sigverify.h"
#include "crypto.h"
#include "sha384.h"
#include <string.h>

enum { LIMBS = 12 };
struct field {
    uint32_t m[LIMBS], rr[LIMBS], one[LIMBS], inv;
    unsigned n;
};

static void from_be(uint32_t *out, unsigned n, const unsigned char *be, size_t bytes)
{
    memset(out, 0, n * sizeof(*out));
    for (size_t i = 0; i < bytes && i < 4 * (size_t)n; ++i) {
        out[i / 4] |= (uint32_t)be[bytes - 1 - i] << (8 * (i % 4));
    }
}
static void from_le(uint32_t *out, unsigned n, const unsigned char *le, size_t bytes)
{
    memset(out, 0, n * sizeof(*out));
    for (size_t i = 0; i < bytes && i < 4 * (size_t)n; ++i) { out[i / 4] |= (uint32_t)le[i] << (8 * (i % 4)); }
}
static int compare(const uint32_t *a, const uint32_t *b, unsigned n)
{
    while (n--) {
        if (a[n] != b[n]) { return a[n] > b[n] ? 1 : -1; }
    }
    return 0;
}
static bool is_zero(const uint32_t *a, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (a[i]) { return false; }
    }
    return true;
}
static uint32_t add_raw(uint32_t *r, const uint32_t *a, const uint32_t *b, unsigned n)
{
    uint64_t carry = 0;
    for (unsigned i = 0; i < n; ++i) {
        carry += (uint64_t)a[i] + b[i];
        r[i] = (uint32_t)carry;
        carry >>= 32;
    }
    return (uint32_t)carry;
}
static uint32_t sub_raw(uint32_t *r, const uint32_t *a, const uint32_t *b, unsigned n)
{
    uint64_t borrow = 0;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t difference = (uint64_t)a[i] - b[i] - borrow;
        r[i] = (uint32_t)difference;
        borrow = difference >> 63;
    }
    return (uint32_t)borrow;
}
static void fadd(const struct field *f, uint32_t *r, const uint32_t *a, const uint32_t *b)
{
    if (add_raw(r, a, b, f->n) || compare(r, f->m, f->n) >= 0) { (void)sub_raw(r, r, f->m, f->n); }
}
static void fsub(const struct field *f, uint32_t *r, const uint32_t *a, const uint32_t *b)
{
    if (sub_raw(r, a, b, f->n)) { (void)add_raw(r, r, f->m, f->n); }
}
/* Montgomery product a * b / 2^(32n) mod m (CIOS); a and b below m. */
static void fmul(const struct field *f, uint32_t *r, const uint32_t *a, const uint32_t *b)
{
    uint32_t t[LIMBS + 2] = {0};
    unsigned n = f->n;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t carry = 0, value;
        for (unsigned j = 0; j < n; ++j) {
            value = (uint64_t)t[j] + (uint64_t)a[j] * b[i] + carry;
            t[j] = (uint32_t)value;
            carry = value >> 32;
        }
        value = (uint64_t)t[n] + carry;
        t[n] = (uint32_t)value;
        t[n + 1] = (uint32_t)(value >> 32);
        uint32_t m = t[0] * f->inv;
        carry = ((uint64_t)t[0] + (uint64_t)m * f->m[0]) >> 32;
        for (unsigned j = 1; j < n; ++j) {
            value = (uint64_t)t[j] + (uint64_t)m * f->m[j] + carry;
            t[j - 1] = (uint32_t)value;
            carry = value >> 32;
        }
        value = (uint64_t)t[n] + carry;
        t[n - 1] = (uint32_t)value;
        t[n] = t[n + 1] + (uint32_t)(value >> 32);
    }
    if (t[n] || compare(t, f->m, n) >= 0) { (void)sub_raw(t, t, f->m, n); }
    memcpy(r, t, n * sizeof(*r));
}
static void field_init(struct field *f, const uint32_t *modulus, unsigned n)
{
    *f = (struct field){.n = n};
    memcpy(f->m, modulus, n * sizeof(*modulus));
    uint32_t x = 1;
    for (unsigned i = 0; i < 5; ++i) { x *= 2 - f->m[0] * x; }
    f->inv = (uint32_t)0 - x;
    f->rr[0] = 1;
    for (unsigned i = 0; i < 64 * n; ++i) { fadd(f, f->rr, f->rr, f->rr); }
    uint32_t unit[LIMBS] = {1};
    fmul(f, f->one, f->rr, unit);
}
static void to_mont(const struct field *f, uint32_t *r, const uint32_t *a) { fmul(f, r, a, f->rr); }
static void from_mont(const struct field *f, uint32_t *r, const uint32_t *a)
{
    uint32_t unit[LIMBS] = {1};
    fmul(f, r, a, unit);
}
/* r = a^e for a Montgomery a and a plain exponent e of n limbs. */
static void fpow(const struct field *f, uint32_t *r, const uint32_t *a, const uint32_t *e)
{
    uint32_t base[LIMBS], result[LIMBS];
    memcpy(base, a, sizeof(base));
    memcpy(result, f->one, sizeof(result));
    for (unsigned bit = 32 * f->n; bit--;) {
        fmul(f, result, result, result);
        if (e[bit / 32] >> (bit % 32) & 1) { fmul(f, result, result, base); }
    }
    memcpy(r, result, f->n * sizeof(*r));
}
static void finv(const struct field *f, uint32_t *r, const uint32_t *a)
{
    uint32_t exponent[LIMBS], two[LIMBS] = {2};
    (void)sub_raw(exponent, f->m, two, f->n);
    fpow(f, r, a, exponent);
}

void sig_digest(enum sig_hash hash, const void *data, size_t bytes, unsigned char out[64])
{
    if (hash == SIG_SHA256) {
        struct sha256 state;
        sha256_init(&state);
        sha256_update(&state, data, bytes);
        sha256_final(&state, out);
        return;
    }
    struct sha384 state;
    if (hash == SIG_SHA384) {
        sha384_init(&state);
    } else {
        sha512_init(&state);
    }
    sha384_update(&state, data, bytes);
    if (hash == SIG_SHA384) {
        sha384_final(&state, out);
    } else {
        sha512_final(&state, out);
    }
}

/* P-384 (FIPS 186-4 D.1.2.4) */
static const unsigned char P384_P[48] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                         0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                         0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff};
static const unsigned char P384_N[48] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                         0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                         0xc7, 0x63, 0x4d, 0x81, 0xf4, 0x37, 0x2d, 0xdf, 0x58, 0x1a, 0x0d, 0xb2,
                                         0x48, 0xb0, 0xa7, 0x7a, 0xec, 0xec, 0x19, 0x6a, 0xcc, 0xc5, 0x29, 0x73};
static const unsigned char P384_B[48] = {0xb3, 0x31, 0x2f, 0xa7, 0xe2, 0x3e, 0xe7, 0xe4, 0x98, 0x8e, 0x05, 0x6b,
                                         0xe3, 0xf8, 0x2d, 0x19, 0x18, 0x1d, 0x9c, 0x6e, 0xfe, 0x81, 0x41, 0x12,
                                         0x03, 0x14, 0x08, 0x8f, 0x50, 0x13, 0x87, 0x5a, 0xc6, 0x56, 0x39, 0x8d,
                                         0x8a, 0x2e, 0xd1, 0x9d, 0x2a, 0x85, 0xc8, 0xed, 0xd3, 0xec, 0x2a, 0xef};
static const unsigned char P384_G[96] = {
    0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e, 0xf3, 0x20, 0xad, 0x74,
    0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98, 0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38,
    0x55, 0x02, 0xf2, 0x5d, 0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7,
    0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf, 0x92, 0x92, 0xdc, 0x29,
    0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c, 0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0,
    0x0a, 0x60, 0xb1, 0xce, 0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f};

struct jacobian {
    uint32_t x[LIMBS], y[LIMBS], z[LIMBS];
};

static void field_be(struct field *f, const unsigned char *modulus, size_t bytes)
{
    uint32_t m[LIMBS];
    from_be(m, (unsigned)((bytes + 3) / 4), modulus, bytes);
    field_init(f, m, (unsigned)((bytes + 3) / 4));
}

/* dbl-2001-b for a = -3 */
static void jacobian_double(const struct field *f, struct jacobian *r, const struct jacobian *a)
{
    if (is_zero(a->z, f->n)) {
        *r = *a;
        return;
    }
    uint32_t delta[LIMBS], gamma[LIMBS], beta[LIMBS], alpha[LIMBS], t[LIMBS], u[LIMBS];
    struct jacobian out;
    fmul(f, delta, a->z, a->z);
    fmul(f, gamma, a->y, a->y);
    fmul(f, beta, a->x, gamma);
    fsub(f, t, a->x, delta);
    fadd(f, u, a->x, delta);
    fmul(f, alpha, t, u);
    fadd(f, t, alpha, alpha);
    fadd(f, alpha, t, alpha);
    fadd(f, t, beta, beta);
    fadd(f, t, t, t);
    fadd(f, u, t, t);
    fmul(f, out.x, alpha, alpha);
    fsub(f, out.x, out.x, u);
    fadd(f, out.z, a->y, a->z);
    fmul(f, out.z, out.z, out.z);
    fsub(f, out.z, out.z, gamma);
    fsub(f, out.z, out.z, delta);
    fsub(f, t, t, out.x);
    fmul(f, out.y, alpha, t);
    fmul(f, u, gamma, gamma);
    fadd(f, u, u, u);
    fadd(f, u, u, u);
    fadd(f, u, u, u);
    fsub(f, out.y, out.y, u);
    *r = out;
}

/* add-2007-bl */
static void jacobian_add(const struct field *f, struct jacobian *r, const struct jacobian *a, const struct jacobian *b)
{
    if (is_zero(a->z, f->n)) {
        *r = *b;
        return;
    }
    if (is_zero(b->z, f->n)) {
        *r = *a;
        return;
    }
    uint32_t z1z1[LIMBS], z2z2[LIMBS], u1[LIMBS], u2[LIMBS], s1[LIMBS], s2[LIMBS], h[LIMBS], i[LIMBS], j[LIMBS],
        rr[LIMBS], v[LIMBS], t[LIMBS];
    fmul(f, z1z1, a->z, a->z);
    fmul(f, z2z2, b->z, b->z);
    fmul(f, u1, a->x, z2z2);
    fmul(f, u2, b->x, z1z1);
    fmul(f, s1, a->y, b->z);
    fmul(f, s1, s1, z2z2);
    fmul(f, s2, b->y, a->z);
    fmul(f, s2, s2, z1z1);
    fsub(f, h, u2, u1);
    fsub(f, rr, s2, s1);
    if (is_zero(h, f->n)) {
        if (is_zero(rr, f->n)) {
            jacobian_double(f, r, a);
        } else {
            memset(r, 0, sizeof(*r));
        }
        return;
    }
    struct jacobian out;
    fadd(f, i, h, h);
    fmul(f, i, i, i);
    fmul(f, j, h, i);
    fadd(f, rr, rr, rr);
    fmul(f, v, u1, i);
    fmul(f, out.x, rr, rr);
    fsub(f, out.x, out.x, j);
    fsub(f, out.x, out.x, v);
    fsub(f, out.x, out.x, v);
    fsub(f, t, v, out.x);
    fmul(f, out.y, rr, t);
    fmul(f, t, s1, j);
    fadd(f, t, t, t);
    fsub(f, out.y, out.y, t);
    fadd(f, t, a->z, b->z);
    fmul(f, t, t, t);
    fsub(f, t, t, z1z1);
    fsub(f, t, t, z2z2);
    fmul(f, out.z, t, h);
    *r = out;
}

/* point in Montgomery Jacobian form when it is a valid affine P-384 point */
static bool p384_load(const struct field *f, const unsigned char point[96], struct jacobian *out)
{
    uint32_t x[LIMBS], y[LIMBS], b[LIMBS], left[LIMBS], right[LIMBS], t[LIMBS];
    from_be(x, 12, point, 48);
    from_be(y, 12, point + 48, 48);
    if (compare(x, f->m, 12) >= 0 || compare(y, f->m, 12) >= 0) { return false; }
    from_be(b, 12, P384_B, 48);
    to_mont(f, out->x, x);
    to_mont(f, out->y, y);
    to_mont(f, b, b);
    fmul(f, left, out->y, out->y);
    fmul(f, right, out->x, out->x);
    fmul(f, right, right, out->x);
    fadd(f, t, out->x, out->x);
    fadd(f, t, t, out->x);
    fsub(f, right, right, t);
    fadd(f, right, right, b);
    memcpy(out->z, f->one, sizeof(out->z));
    return !compare(left, right, 12);
}

bool p384_point_valid(const unsigned char point[96])
{
    struct field p;
    struct jacobian loaded;
    if (!point) { return false; }
    field_be(&p, P384_P, sizeof(P384_P));
    return p384_load(&p, point, &loaded);
}

bool ecdsa_p384_verify(
    const unsigned char point[96], const unsigned char *digest, size_t digest_bytes, const unsigned char r[48],
    const unsigned char s[48])
{
    if (!point || !digest || !digest_bytes || !r || !s) { return false; }
    struct field p, n;
    struct jacobian q, g, gq, sum = {0};
    field_be(&p, P384_P, sizeof(P384_P));
    field_be(&n, P384_N, sizeof(P384_N));
    if (!p384_load(&p, point, &q) || !p384_load(&p, P384_G, &g)) { return false; }
    uint32_t rv[LIMBS], sv[LIMBS], e[LIMBS], w[LIMBS], u1[LIMBS], u2[LIMBS], t[LIMBS];
    from_be(rv, 12, r, 48);
    from_be(sv, 12, s, 48);
    if (is_zero(rv, 12) || is_zero(sv, 12) || compare(rv, n.m, 12) >= 0 || compare(sv, n.m, 12) >= 0) { return false; }
    from_be(e, 12, digest, digest_bytes > 48 ? 48 : digest_bytes);
    if (compare(e, n.m, 12) >= 0) { (void)sub_raw(e, e, n.m, 12); }
    to_mont(&n, sv, sv);
    finv(&n, w, sv);
    to_mont(&n, t, e);
    fmul(&n, u1, t, w);
    from_mont(&n, u1, u1);
    to_mont(&n, t, rv);
    fmul(&n, u2, t, w);
    from_mont(&n, u2, u2);
    jacobian_add(&p, &gq, &g, &q);
    for (unsigned bit = 384; bit--;) {
        jacobian_double(&p, &sum, &sum);
        unsigned pick = (u1[bit / 32] >> (bit % 32) & 1) | (u2[bit / 32] >> (bit % 32) & 1) << 1;
        if (pick) { jacobian_add(&p, &sum, &sum, pick == 1 ? &g : pick == 2 ? &q : &gq); }
    }
    if (is_zero(sum.z, 12)) { return false; }
    uint32_t inverse[LIMBS], x[LIMBS];
    finv(&p, inverse, sum.z);
    fmul(&p, inverse, inverse, inverse);
    fmul(&p, x, sum.x, inverse);
    from_mont(&p, x, x);
    if (compare(x, n.m, 12) >= 0) { (void)sub_raw(x, x, n.m, 12); }
    return !compare(x, rv, 12);
}

static bool der_take(const unsigned char **p, size_t *left, unsigned tag, const unsigned char **value, size_t *bytes)
{
    if (*left < 2 || (*p)[0] != tag) { return false; }
    size_t at = 2, n = (*p)[1];
    if (n == 0x81) {
        if (*left < 3 || (*p)[2] < 128) { return false; }
        n = (*p)[2];
        at = 3;
    } else if (n & 128) {
        return false;
    }
    if (n > *left - at) { return false; }
    *value = *p + at;
    *bytes = n;
    *p += at + n;
    *left -= at + n;
    return true;
}
static bool der_scalar(const unsigned char **p, size_t *left, size_t bytes, unsigned char *out)
{
    const unsigned char *value;
    size_t n;
    if (!der_take(p, left, 2, &value, &n) || !n || value[0] & 128) { return false; }
    if (!value[0]) {
        if (n == 1 || !(value[1] & 128)) { return false; }
        ++value;
        --n;
    }
    if (n > bytes) { return false; }
    memset(out, 0, bytes - n);
    memcpy(out + bytes - n, value, n);
    return true;
}
bool ecdsa_decode_der(const void *data, size_t length, size_t bytes, unsigned char *r, unsigned char *s)
{
    const unsigned char *p = data, *sequence;
    size_t left = length, inner;
    if (!data || !r || !s || (bytes != 32 && bytes != 48) || !der_take(&p, &left, 0x30, &sequence, &inner) || left) {
        return false;
    }
    return der_scalar(&sequence, &inner, bytes, r) && der_scalar(&sequence, &inner, bytes, s) && !inner;
}

/* Ed25519 (RFC 8032) over GF(2^255 - 19) in extended coordinates */
struct edwards {
    uint32_t x[LIMBS], y[LIMBS], z[LIMBS], t[LIMBS];
};
struct curve25519 {
    struct field p, l;
    uint32_t d2[LIMBS], d[LIMBS], sqrt_m1[LIMBS];
};

static void curve_init(struct curve25519 *c)
{
    uint32_t m[LIMBS] = {0xffffffed, 0xffffffff, 0xffffffff, 0xffffffff,
                         0xffffffff, 0xffffffff, 0xffffffff, 0x7fffffff};
    field_init(&c->p, m, 8);
    const uint32_t l[LIMBS] = {0x5cf5d3ed, 0x5812631a, 0xa2f79cd6, 0x14def9de, 0, 0, 0, 0x10000000};
    field_init(&c->l, l, 8);
    /* d = -121665 / 121666 */
    uint32_t a[LIMBS] = {121665}, b[LIMBS] = {121666}, zero[LIMBS] = {0}, e[LIMBS];
    to_mont(&c->p, a, a);
    to_mont(&c->p, b, b);
    finv(&c->p, b, b);
    fmul(&c->p, c->d, a, b);
    fsub(&c->p, c->d, zero, c->d);
    fadd(&c->p, c->d2, c->d, c->d);
    /* sqrt(-1) = 2^((p - 1) / 4); (p - 1) / 4 = 2^253 - 5 */
    uint32_t two[LIMBS] = {2};
    memset(e, 0xff, 8 * sizeof(*e));
    e[0] = 0xfffffffb;
    e[7] = 0x1fffffff;
    to_mont(&c->p, two, two);
    fpow(&c->p, c->sqrt_m1, two, e);
}

static void edwards_add(const struct curve25519 *c, struct edwards *r, const struct edwards *p, const struct edwards *q)
{
    const struct field *f = &c->p;
    uint32_t a[LIMBS], b[LIMBS], cc[LIMBS], d[LIMBS], e[LIMBS], ff[LIMBS], g[LIMBS], h[LIMBS], t[LIMBS];
    fsub(f, a, p->y, p->x);
    fsub(f, t, q->y, q->x);
    fmul(f, a, a, t);
    fadd(f, b, p->y, p->x);
    fadd(f, t, q->y, q->x);
    fmul(f, b, b, t);
    fmul(f, cc, p->t, c->d2);
    fmul(f, cc, cc, q->t);
    fmul(f, d, p->z, q->z);
    fadd(f, d, d, d);
    fsub(f, e, b, a);
    fsub(f, ff, d, cc);
    fadd(f, g, d, cc);
    fadd(f, h, b, a);
    fmul(f, r->x, e, ff);
    fmul(f, r->y, g, h);
    fmul(f, r->t, e, h);
    fmul(f, r->z, ff, g);
}

static void
edwards_multiply(const struct curve25519 *c, struct edwards *r, const uint32_t *scalar, const struct edwards *point)
{
    struct edwards sum = {0};
    memcpy(sum.y, c->p.one, sizeof(sum.y));
    memcpy(sum.z, c->p.one, sizeof(sum.z));
    for (unsigned bit = 256; bit--;) {
        edwards_add(c, &sum, &sum, &sum);
        if (scalar[bit / 32] >> (bit % 32) & 1) { edwards_add(c, &sum, &sum, point); }
    }
    *r = sum;
}

static bool edwards_decode(const struct curve25519 *c, const unsigned char in[32], struct edwards *out)
{
    const struct field *f = &c->p;
    unsigned char bytes[32];
    memcpy(bytes, in, 32);
    unsigned sign = bytes[31] >> 7;
    bytes[31] &= 127;
    uint32_t y[LIMBS], y2[LIMBS], u[LIMBS], v[LIMBS], v3[LIMBS], x[LIMBS], t[LIMBS], e[LIMBS], zero[LIMBS] = {0};
    from_le(y, 8, bytes, 32);
    if (compare(y, f->m, 8) >= 0) { return false; }
    to_mont(f, out->y, y);
    fmul(f, y2, out->y, out->y);
    fsub(f, u, y2, f->one);
    fmul(f, v, c->d, y2);
    fadd(f, v, v, f->one);
    /* x = u v^3 (u v^7)^((p - 5) / 8); (p - 5) / 8 = 2^252 - 3 */
    fmul(f, v3, v, v);
    fmul(f, v3, v3, v);
    fmul(f, t, v3, v3);
    fmul(f, t, t, v);
    fmul(f, t, t, u);
    memset(e, 0xff, 8 * sizeof(*e));
    e[0] = 0xfffffffd;
    e[7] = 0x0fffffff;
    fpow(f, t, t, e);
    fmul(f, x, u, v3);
    fmul(f, x, x, t);
    fmul(f, t, x, x);
    fmul(f, t, t, v);
    if (compare(t, u, 8)) {
        fadd(f, t, t, u);
        if (!is_zero(t, 8)) { return false; }
        fmul(f, x, x, c->sqrt_m1);
    }
    from_mont(f, t, x);
    if (is_zero(t, 8) && sign) { return false; }
    if ((t[0] & 1) != sign) { fsub(f, x, zero, x); }
    memcpy(out->x, x, sizeof(out->x));
    memcpy(out->z, f->one, sizeof(out->z));
    fmul(f, out->t, out->x, out->y);
    return true;
}

bool ed25519_verify(
    const unsigned char public_key[32], const void *message, size_t bytes, const unsigned char signature[64])
{
    if (!public_key || (!message && bytes) || !signature) { return false; }
    struct curve25519 c;
    curve_init(&c);
    struct edwards a, r, base, left, right;
    if (!edwards_decode(&c, public_key, &a) || !edwards_decode(&c, signature, &r)) { return false; }
    uint32_t s[LIMBS], k[LIMBS], high[LIMBS];
    from_le(s, 8, signature + 32, 32);
    if (compare(s, c.l.m, 8) >= 0) { return false; }
    /* k = SHA-512(R || A || M) mod L = (high * 2^256 + low) mod L */
    struct sha384 hash;
    unsigned char digest[64];
    sha512_init(&hash);
    sha384_update(&hash, signature, 32);
    sha384_update(&hash, public_key, 32);
    if (bytes) { sha384_update(&hash, message, bytes); }
    sha512_final(&hash, digest);
    from_le(k, 8, digest, 32);
    from_le(high, 8, digest + 32, 32);
    while (compare(k, c.l.m, 8) >= 0) { (void)sub_raw(k, k, c.l.m, 8); }
    while (compare(high, c.l.m, 8) >= 0) { (void)sub_raw(high, high, c.l.m, 8); }
    to_mont(&c.l, high, high);
    fadd(&c.l, k, k, high);
    /* B = (x, 4/5) with x even */
    uint32_t four[LIMBS] = {4}, five[LIMBS] = {5};
    unsigned char encoded[32];
    to_mont(&c.p, four, four);
    to_mont(&c.p, five, five);
    finv(&c.p, five, five);
    fmul(&c.p, four, four, five);
    from_mont(&c.p, four, four);
    for (unsigned i = 0; i < 32; ++i) { encoded[i] = (unsigned char)(four[i / 4] >> (8 * (i % 4))); }
    if (!edwards_decode(&c, encoded, &base)) { return false; }
    /* [S]B == R + [k]A */
    edwards_multiply(&c, &left, s, &base);
    edwards_multiply(&c, &right, k, &a);
    edwards_add(&c, &right, &right, &r);
    uint32_t p1[LIMBS], p2[LIMBS];
    fmul(&c.p, p1, left.x, right.z);
    fmul(&c.p, p2, right.x, left.z);
    if (compare(p1, p2, 8)) { return false; }
    fmul(&c.p, p1, left.y, right.z);
    fmul(&c.p, p2, right.y, left.z);
    return !compare(p1, p2, 8);
}

bool rsa_verify_digest(
    const struct rsa_public *key, enum sig_hash hash, const unsigned char *digest, const unsigned char *signature,
    size_t bytes, bool pss, size_t salt_bytes)
{
    static const unsigned char prefixes[3][19] = {
        {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04,
         0x20},
        {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04,
         0x30},
        {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04,
         0x40}};
    unsigned char em[RSA_MAX_BYTES];
    size_t h = (size_t)hash;
    if (!digest || (h != SIG_SHA256 && h != SIG_SHA384 && h != SIG_SHA512) || !rsa_recover(key, signature, bytes, em)) {
        return false;
    }
    if (!pss) {
        const unsigned char *prefix = prefixes[h == SIG_SHA256 ? 0 : h == SIG_SHA384 ? 1 : 2];
        size_t delimiter = bytes - sizeof(prefixes[0]) - h - 1;
        if (em[0] || em[1] != 1 || em[delimiter] || delimiter < 10) { return false; }
        for (size_t i = 2; i < delimiter; ++i) {
            if (em[i] != 0xff) { return false; }
        }
        return crypto_equal(em + delimiter + 1, prefix, sizeof(prefixes[0])) && crypto_equal(em + bytes - h, digest, h);
    }
    if (bytes < h + salt_bytes + 2 || em[bytes - 1] != 0xbc || (em[0] & 0x80)) { return false; }
    size_t db_bytes = bytes - h - 1;
    const unsigned char *check = em + db_bytes;
    unsigned char seed[64 + 4], mask[64];
    memcpy(seed, check, h);
    for (uint32_t counter = 0; (size_t)counter * h < db_bytes; ++counter) {
        for (unsigned i = 0; i < 4; ++i) { seed[h + i] = (unsigned char)(counter >> (24 - 8 * i)); }
        sig_digest(hash, seed, h + 4, mask);
        for (size_t i = 0; i < h && counter * h + i < db_bytes; ++i) { em[counter * h + i] ^= mask[i]; }
    }
    em[0] &= 0x7f;
    size_t pad = db_bytes - salt_bytes - 1;
    for (size_t i = 0; i < pad; ++i) {
        if (em[i]) { return false; }
    }
    if (em[pad] != 1) { return false; }
    unsigned char message[8 + 64 + RSA_MAX_BYTES];
    memset(message, 0, 8);
    memcpy(message + 8, digest, h);
    memcpy(message + 8 + h, em + pad + 1, salt_bytes);
    sig_digest(hash, message, 8 + h + salt_bytes, mask);
    return crypto_equal(mask, check, h);
}
