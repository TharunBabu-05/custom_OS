/* Signed big integers (task 670); see bigint.h. Division is Knuth's
 * algorithm D as in Hacker's Delight (divmnu), so only 32x32->64-bit
 * products are needed and no 128-bit arithmetic or libgcc helper. */
#include "bigint.h"

void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);

static void normalize(struct bn *n)
{
    while (n->used && !n->limb[n->used - 1]) { --n->used; }
    if (!n->used) { n->negative = false; }
}

void bn_set_u64(struct bn *n, uint64_t v)
{
    n->limb[0] = (uint32_t)v;
    n->limb[1] = (uint32_t)(v >> 32);
    n->used = 2;
    n->negative = false;
    normalize(n);
}

bool bn_is_zero(const struct bn *n) { return !n->used; }

static int compare_magnitude(const struct bn *a, const struct bn *b)
{
    if (a->used != b->used) { return a->used < b->used ? -1 : 1; }
    for (unsigned i = a->used; i-- > 0;) {
        if (a->limb[i] != b->limb[i]) { return a->limb[i] < b->limb[i] ? -1 : 1; }
    }
    return 0;
}

int bn_compare(const struct bn *a, const struct bn *b)
{
    if (a->negative != b->negative) { return a->negative ? -1 : 1; }
    int c = compare_magnitude(a, b);
    return a->negative ? -c : c;
}

/* r = |a| + |b| */
static bool add_magnitude(struct bn *r, const struct bn *a, const struct bn *b)
{
    unsigned n = a->used > b->used ? a->used : b->used;
    uint64_t carry = 0;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t s = carry + (i < a->used ? a->limb[i] : 0) + (i < b->used ? b->limb[i] : 0);
        r->limb[i] = (uint32_t)s;
        carry = s >> 32;
    }
    if (carry) {
        if (n == BN_LIMBS) { return false; }
        r->limb[n++] = (uint32_t)carry;
    }
    r->used = n;
    return true;
}

/* r = |a| - |b| for |a| >= |b| */
static void sub_magnitude(struct bn *r, const struct bn *a, const struct bn *b)
{
    int64_t borrow = 0;
    for (unsigned i = 0; i < a->used; ++i) {
        int64_t d = (int64_t)a->limb[i] - (i < b->used ? b->limb[i] : 0) - borrow;
        borrow = d < 0;
        r->limb[i] = (uint32_t)(d + (borrow ? INT64_C(1) << 32 : 0));
    }
    r->used = a->used;
}

static bool signed_add(struct bn *r, const struct bn *a, const struct bn *b, bool negate_b)
{
    struct bn x = *a, y = *b;
    if (negate_b && y.used) { y.negative = !y.negative; }
    bool ok = true;
    if (x.negative == y.negative) {
        ok = add_magnitude(r, &x, &y);
        r->negative = x.negative;
    } else if (compare_magnitude(&x, &y) >= 0) {
        sub_magnitude(r, &x, &y);
        r->negative = x.negative;
    } else {
        sub_magnitude(r, &y, &x);
        r->negative = y.negative;
    }
    normalize(r);
    return ok;
}

bool bn_add(struct bn *r, const struct bn *a, const struct bn *b) { return signed_add(r, a, b, false); }
bool bn_sub(struct bn *r, const struct bn *a, const struct bn *b) { return signed_add(r, a, b, true); }

bool bn_mul(struct bn *r, const struct bn *a, const struct bn *b)
{
    static uint32_t t[2 * BN_LIMBS];
    unsigned n = a->used + b->used;
    memset(t, 0, n * sizeof(t[0]));
    for (unsigned i = 0; i < a->used; ++i) {
        uint64_t carry = 0;
        for (unsigned j = 0; j < b->used; ++j) {
            uint64_t p = (uint64_t)a->limb[i] * b->limb[j] + t[i + j] + carry;
            t[i + j] = (uint32_t)p;
            carry = p >> 32;
        }
        t[i + b->used] = (uint32_t)carry;
    }
    while (n && !t[n - 1]) { --n; }
    if (n > BN_LIMBS) { return false; }
    bool negative = a->negative != b->negative;
    memcpy(r->limb, t, n * sizeof(t[0]));
    r->used = n;
    r->negative = negative;
    normalize(r);
    return true;
}

bool bn_divmod(struct bn *q, struct bn *r, const struct bn *a, const struct bn *b)
{
    if (!b->used) { return false; }
    static struct bn quotient, remainder;
    bool qneg = a->negative != b->negative, rneg = a->negative;
    if (compare_magnitude(a, b) < 0) {
        remainder = *a;
        quotient.used = 0;
    } else if (b->used == 1) {
        uint64_t rest = 0, d = b->limb[0];
        for (unsigned i = a->used; i-- > 0;) {
            uint64_t cur = rest << 32 | a->limb[i];
            quotient.limb[i] = (uint32_t)(cur / d);
            rest = cur % d;
        }
        quotient.used = a->used;
        remainder.limb[0] = (uint32_t)rest;
        remainder.used = 1;
    } else {
        static uint32_t un[BN_LIMBS + 1], vn[BN_LIMBS];
        unsigned m = a->used, n = b->used;
        int s = __builtin_clz(b->limb[n - 1]);
        for (unsigned i = n - 1; i > 0; --i) { vn[i] = b->limb[i] << s | (s ? b->limb[i - 1] >> (32 - s) : 0); }
        vn[0] = b->limb[0] << s;
        un[m] = s ? a->limb[m - 1] >> (32 - s) : 0;
        for (unsigned i = m - 1; i > 0; --i) { un[i] = a->limb[i] << s | (s ? a->limb[i - 1] >> (32 - s) : 0); }
        un[0] = a->limb[0] << s;
        const uint64_t base = UINT64_C(1) << 32;
        for (int j = (int)(m - n); j >= 0; --j) {
            uint64_t num = (uint64_t)un[j + n] << 32 | un[j + n - 1];
            uint64_t qhat = num / vn[n - 1], rhat = num % vn[n - 1];
            while (qhat >= base || qhat * vn[n - 2] > (rhat << 32 | un[j + n - 2])) {
                --qhat;
                rhat += vn[n - 1];
                if (rhat >= base) { break; }
            }
            int64_t t, k = 0;
            for (unsigned i = 0; i < n; ++i) {
                uint64_t p = qhat * vn[i];
                t = (int64_t)un[i + j] - k - (int64_t)(p & 0xffffffffu);
                un[i + j] = (uint32_t)t;
                k = (int64_t)(p >> 32) - (t >> 32);
            }
            t = (int64_t)un[j + n] - k;
            un[j + n] = (uint32_t)t;
            quotient.limb[j] = (uint32_t)qhat;
            if (t < 0) {
                --quotient.limb[j];
                uint64_t carry = 0;
                for (unsigned i = 0; i < n; ++i) {
                    uint64_t sum = (uint64_t)un[i + j] + vn[i] + carry;
                    un[i + j] = (uint32_t)sum;
                    carry = sum >> 32;
                }
                un[j + n] += (uint32_t)carry;
            }
        }
        quotient.used = m - n + 1;
        for (unsigned i = 0; i < n; ++i) { remainder.limb[i] = un[i] >> s | (s ? un[i + 1] << (32 - s) : 0); }
        remainder.used = n;
    }
    quotient.negative = qneg;
    remainder.negative = rneg;
    normalize(&quotient);
    normalize(&remainder);
    if (q) { *q = quotient; }
    if (r) { *r = remainder; }
    return true;
}

bool bn_pow(struct bn *r, const struct bn *a, const struct bn *e)
{
    if (e->negative) { return false; }
    static struct bn base, result;
    base = *a;
    bn_set_u64(&result, 1);
    for (unsigned i = 0; i < e->used; ++i) {
        for (int bit = 0; bit < 32; ++bit) {
            if (e->limb[i] >> bit & 1 && !bn_mul(&result, &result, &base)) { return false; }
            bool last = i + 1 == e->used && !(e->limb[i] >> bit >> 1);
            if (last) { break; }
            if (!bn_mul(&base, &base, &base)) { return false; }
        }
    }
    *r = result;
    return true;
}

bool bn_powmod(struct bn *r, const struct bn *a, const struct bn *e, const struct bn *m)
{
    if (e->negative || !m->used) { return false; }
    static struct bn base, result, modulus;
    modulus = *m;
    modulus.negative = false;
    base = *a;
    base.negative = false;
    if (!bn_divmod(NULL, &base, &base, &modulus)) { return false; }
    bn_set_u64(&result, 1);
    if (!bn_divmod(NULL, &result, &result, &modulus)) { return false; }
    for (unsigned i = 0; i < e->used; ++i) {
        for (int bit = 0; bit < 32; ++bit) {
            if (e->limb[i] >> bit & 1) {
                if (!bn_mul(&result, &result, &base) || !bn_divmod(NULL, &result, &result, &modulus)) { return false; }
            }
            if (!bn_mul(&base, &base, &base) || !bn_divmod(NULL, &base, &base, &modulus)) { return false; }
        }
    }
    bool odd = e->used && (e->limb[0] & 1);
    if (a->negative && odd && result.used) { result.negative = true; }
    *r = result;
    return true;
}

void bn_gcd(struct bn *r, const struct bn *a, const struct bn *b)
{
    static struct bn x, y, t;
    x = *a;
    y = *b;
    x.negative = y.negative = false;
    while (y.used) {
        (void)bn_divmod(NULL, &t, &x, &y);
        x = y;
        y = t;
    }
    *r = x;
}

bool bn_sqrt(struct bn *r, const struct bn *a)
{
    if (a->negative) { return false; }
    if (!a->used) {
        r->used = 0;
        r->negative = false;
        return true;
    }
    static struct bn x, y, q;
    unsigned bits = 32 * (a->used - 1) + (32 - (unsigned)__builtin_clz(a->limb[a->used - 1]));
    /* 2^ceil(bits/2) is at least the root; Newton's steps fall monotonically to it. */
    unsigned shift = (bits + 1) / 2;
    memset(x.limb, 0, sizeof(x.limb));
    x.limb[shift / 32] = UINT32_C(1) << (shift % 32);
    x.used = shift / 32 + 1;
    x.negative = false;
    for (;;) {
        (void)bn_divmod(&q, NULL, a, &x);
        (void)bn_add(&y, &x, &q);
        struct bn two;
        bn_set_u64(&two, 2);
        (void)bn_divmod(&y, NULL, &y, &two);
        if (compare_magnitude(&y, &x) >= 0) { break; }
        x = y;
    }
    *r = x;
    return true;
}

static bool mul_small_add(struct bn *n, uint32_t factor, uint32_t addend)
{
    uint64_t carry = addend;
    for (unsigned i = 0; i < n->used; ++i) {
        uint64_t p = (uint64_t)n->limb[i] * factor + carry;
        n->limb[i] = (uint32_t)p;
        carry = p >> 32;
    }
    if (carry) {
        if (n->used == BN_LIMBS) { return false; }
        n->limb[n->used++] = (uint32_t)carry;
    }
    return true;
}

bool bn_parse(struct bn *n, const char *text, size_t bytes, unsigned radix)
{
    n->used = 0;
    n->negative = false;
    size_t i = 0;
    bool negative = false;
    if (i < bytes && (text[i] == '-' || text[i] == '_')) {
        negative = true;
        ++i;
    }
    if (i == bytes || radix < 2 || radix > 16) { return false; }
    for (; i < bytes; ++i) {
        char c = text[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0')
            : c >= 'A' && c <= 'F'        ? (unsigned)(c - 'A' + 10)
            : c >= 'a' && c <= 'f'        ? (unsigned)(c - 'a' + 10)
                                          : 99;
        if (d >= radix || !mul_small_add(n, radix, d)) { return false; }
    }
    n->negative = negative;
    normalize(n);
    return true;
}

size_t bn_format(const struct bn *a, unsigned radix, char *out, size_t capacity)
{
    static struct bn t;
    t = *a;
    size_t n = 0;
    do {
        uint64_t rest = 0;
        for (unsigned i = t.used; i-- > 0;) {
            uint64_t cur = rest << 32 | t.limb[i];
            t.limb[i] = (uint32_t)(cur / radix);
            rest = cur % radix;
        }
        while (t.used && !t.limb[t.used - 1]) { --t.used; }
        if (n + 2 >= capacity) { return 0; }
        out[n++] = "0123456789ABCDEF"[rest];
    } while (t.used);
    if (a->negative) { out[n++] = '-'; }
    for (size_t i = 0; i < n / 2; ++i) {
        char c = out[i];
        out[i] = out[n - 1 - i];
        out[n - 1 - i] = c;
    }
    out[n] = 0;
    return n;
}
