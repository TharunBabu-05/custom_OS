/* ustats (task 705); see ustats.h. The definitions follow CPython 3.12's
 * Lib/statistics.py: mean, median, mode, variance (sum of squared
 * deviations over n - 1), pvariance (over n), their square roots, and
 * quantiles(n=100). Here they are exact fractions, rounded once. */
#include "ustats.h"
#include "bigint.h"

enum { SCALE = 1000000000 };

static bool digit(char c) { return c >= '0' && c <= '9'; }

bool us_parse(const char *s, size_t n, us_value *out)
{
    size_t i = 0;
    bool negative = false, any = false, dot = false;
    if (i < n && (s[i] == '-' || s[i] == '+')) { negative = s[i++] == '-'; }
    char digits[64];
    unsigned count = 0;
    long decimals = 0;
    for (; i < n && (digit(s[i]) || (s[i] == '.' && !dot)); ++i) {
        if (s[i] == '.') {
            dot = true;
            continue;
        }
        any = true;
        decimals += dot;
        if (!count && s[i] == '0') { continue; }
        if (count == sizeof(digits)) { return false; }
        digits[count++] = s[i];
    }
    if (!any) { return false; }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        bool minus = ++i < n && s[i] == '-';
        i += i < n && (s[i] == '-' || s[i] == '+');
        if (i == n || !digit(s[i])) { return false; }
        long e = 0;
        for (; i < n && digit(s[i]); ++i) {
            if (e < 1000) { e = e * 10 + (s[i] - '0'); }
        }
        decimals -= minus ? -e : e;
    }
    if (i != n) { return false; }
    /* Trailing zeros only scale the value; then 10^-9 units must be whole
     * and, with 28 integer digits at most, 37 digits fit in 127 bits. */
    while (count && digits[count - 1] == '0') {
        --count;
        --decimals;
    }
    long scale = US_DECIMALS - decimals;
    if (!count) { scale = 0; }
    if (scale < 0 || count + scale > 37) { return false; }
    unsigned __int128 v = 0;
    for (unsigned k = 0; k < count; ++k) { v = v * 10 + (unsigned)(digits[k] - '0'); }
    while (scale-- > 0) { v *= 10; }
    *out = negative ? -(us_value)v : (us_value)v;
    return true;
}

void us_defaults(struct us_options *o)
{
    o->decimals = 6;
    o->inclusive = false;
    o->count = 3;
    o->percentiles[0] = 25;
    o->percentiles[1] = 50;
    o->percentiles[2] = 75;
}

/* Fractions ----------------------------------------------------------------- */

static void from_value(us_value v, struct bn *out)
{
    static struct bn high, shift, t;
    unsigned __int128 m = v < 0 ? -(unsigned __int128)v : (unsigned __int128)v;
    bn_set_u64(&high, (uint64_t)(m >> 64));
    bn_set_u64(&shift, 1);
    shift.limb[0] = 0;
    shift.limb[1] = 0;
    shift.limb[2] = 1;
    shift.used = 3;
    (void)bn_mul(&t, &high, &shift);
    bn_set_u64(&high, (uint64_t)m);
    (void)bn_add(out, &t, &high);
    out->negative = v < 0 && out->used;
}

static void set_small(struct bn *b, int64_t v)
{
    bn_set_u64(b, (uint64_t)(v < 0 ? -v : v));
    b->negative = v < 0 && b->used;
}

static void times_small(struct bn *a, int64_t factor)
{
    static struct bn f, t;
    set_small(&f, factor);
    (void)bn_mul(&t, a, &f);
    *a = t;
}

static void times_ten(struct bn *a, unsigned e)
{
    while (e >= 9) {
        times_small(a, SCALE);
        e -= 9;
    }
    while (e--) { times_small(a, 10); }
}

static size_t put_u(char *out, size_t n, uint64_t v)
{
    char d[24];
    unsigned k = 0;
    do {
        d[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (k) { out[n++] = d[--k]; }
    return n;
}

/* num / den with decimals digits after the point, half to even, without
 * trailing zeros. den > 0. */
static size_t fraction_text(const struct bn *num, const struct bn *den, unsigned decimals, char *out)
{
    static struct bn a, q, r, twice, one;
    a = *num;
    a.negative = false;
    times_ten(&a, decimals);
    (void)bn_divmod(&q, &r, &a, den);
    (void)bn_add(&twice, &r, &r);
    int side = bn_compare(&twice, den);
    if (side > 0 || (side == 0 && q.used && (q.limb[0] & 1))) {
        bn_set_u64(&one, 1);
        (void)bn_add(&q, &q, &one);
    }
    size_t n = 0;
    if (num->negative && q.used) { out[n++] = '-'; }
    char digits[96], fraction[US_DECIMALS_MAX];
    size_t count = bn_format(&q, 10, digits, sizeof(digits));
    size_t whole = count > decimals ? count - decimals : 0;
    if (!whole) { out[n++] = '0'; }
    for (size_t i = 0; i < whole; ++i) { out[n++] = digits[i]; }
    size_t last = 0;
    for (size_t k = 0; k < decimals; ++k) {
        size_t at = count + k; /* the digit at decimals - k places from the end */
        fraction[k] = at >= decimals ? digits[at - decimals] : '0';
        if (fraction[k] != '0') { last = k + 1; }
    }
    if (last) {
        out[n++] = '.';
        for (size_t k = 0; k < last; ++k) { out[n++] = fraction[k]; }
    }
    out[n] = 0;
    return n;
}

/* sqrt(num / den) with decimals digits, correctly rounded, half to even. */
static size_t root_text(const struct bn *num, const struct bn *den, unsigned decimals, char *out)
{
    static struct bn x, q, r, root, left, right, t, four;
    x = *num;
    times_ten(&x, 2 * decimals);
    (void)bn_divmod(&q, &r, &x, den);
    (void)bn_sqrt(&root, &q); /* floor(sqrt(X)) is floor(sqrt(floor(X))) */
    /* Round up when X >= (root + 1/2)^2, that is 4 num 10^2d >= (4 root^2 + 4 root + 1) den. */
    bn_set_u64(&four, 4);
    (void)bn_mul(&left, &x, &four);
    (void)bn_mul(&t, &root, &root);
    (void)bn_add(&t, &t, &root);
    (void)bn_mul(&right, &t, &four);
    bn_set_u64(&t, 1);
    (void)bn_add(&right, &right, &t);
    (void)bn_mul(&t, &right, den);
    int side = bn_compare(&left, &t);
    if (side > 0 || (side == 0 && root.used && (root.limb[0] & 1))) {
        bn_set_u64(&t, 1);
        (void)bn_add(&root, &root, &t);
    }
    static struct bn scale;
    bn_set_u64(&scale, 1);
    times_ten(&scale, decimals);
    return fraction_text(&root, &scale, decimals, out);
}

/* Report ---------------------------------------------------------------------- */

static void sort_index(const us_value *v, uint32_t *index, uint32_t *temp, size_t n)
{
    uint32_t *from = index, *to = temp;
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t left = 0; left < n; left += 2 * width) {
            size_t middle = left + width < n ? left + width : n, right = middle + width < n ? middle + width : n;
            size_t i = left, j = middle, k = left;
            while (i < middle && j < right) { to[k++] = v[from[j]] < v[from[i]] ? from[j++] : from[i++]; }
            while (i < middle) { to[k++] = from[i++]; }
            while (j < right) { to[k++] = from[j++]; }
        }
        uint32_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != index) {
        for (size_t i = 0; i < n; ++i) { index[i] = from[i]; }
    }
}

struct out {
    us_write write;
    void *context;
    bool ok;
};

static void line(struct out *o, const char *name, const char *value)
{
    size_t a = 0, b = 0;
    while (name[a]) { ++a; }
    while (value[b]) { ++b; }
    o->ok = o->ok && o->write(o->context, name, a) && o->write(o->context, " ", 1) && o->write(o->context, value, b) &&
        o->write(o->context, "\n", 1);
}

bool us_report(
    const us_value *values, size_t n, uint32_t *index, uint32_t *temp, const struct us_options *options, us_write write,
    void *context)
{
    static struct bn sum, squares, x, t, num, den, scale;
    struct out o = {write, context, true};
    unsigned d = options->decimals;
    char text[160];
    if (!n) { return false; }
    for (size_t i = 0; i < n; ++i) { index[i] = (uint32_t)i; }
    sort_index(values, index, temp, n);
    bn_set_u64(&sum, 0);
    bn_set_u64(&squares, 0);
    for (size_t i = 0; i < n; ++i) {
        from_value(values[i], &x);
        (void)bn_add(&sum, &sum, &x);
        (void)bn_mul(&t, &x, &x);
        (void)bn_add(&squares, &squares, &t);
    }
    bn_set_u64(&scale, SCALE);
    text[put_u(text, 0, n)] = 0;
    line(&o, "count", text);
    fraction_text(&sum, &scale, d, text);
    line(&o, "sum", text);
    from_value(values[index[0]], &x);
    fraction_text(&x, &scale, d, text);
    line(&o, "min", text);
    from_value(values[index[n - 1]], &x);
    fraction_text(&x, &scale, d, text);
    line(&o, "max", text);
    den = scale;
    times_small(&den, (int64_t)n);
    fraction_text(&sum, &den, d, text);
    line(&o, "mean", text);
    /* median: the middle value, or the mean of the two middle ones. */
    from_value(values[index[n / 2]], &x);
    den = scale;
    if (!(n & 1)) {
        from_value(values[index[n / 2 - 1]], &t);
        (void)bn_add(&x, &x, &t);
        times_small(&den, 2);
    }
    fraction_text(&x, &den, d, text);
    line(&o, "median", text);
    /* mode: the longest run of equal values; a stable sort puts each
     * run's first occurrence first, and ties go to the earliest. */
    size_t best = 0, best_count = 0;
    for (size_t i = 0, j; i < n; i = j) {
        for (j = i + 1; j < n && values[index[j]] == values[index[i]]; ++j) {}
        if (j - i > best_count || (j - i == best_count && index[i] < index[best])) {
            best = i;
            best_count = j - i;
        }
    }
    from_value(values[index[best]], &x);
    fraction_text(&x, &scale, d, text);
    line(&o, "mode", text);
    /* The sum of squared deviations is (n Q - S^2) / n, in 10^-18 units. */
    num = squares;
    times_small(&num, (int64_t)n);
    (void)bn_mul(&t, &sum, &sum);
    (void)bn_sub(&num, &num, &t);
    for (int sample = 1; sample >= 0; --sample) {
        bool defined = !sample || n > 1;
        bn_set_u64(&den, SCALE);
        times_small(&den, SCALE);
        times_small(&den, (int64_t)n);
        times_small(&den, (int64_t)n - sample);
        if (defined) { root_text(&num, &den, d, text); }
        line(&o, sample ? "stdev" : "pstdev", defined ? text : "-");
        if (defined) { fraction_text(&num, &den, d, text); }
        line(&o, sample ? "variance" : "pvariance", defined ? text : "-");
    }
    for (unsigned p = 0; p < options->count; ++p) {
        int64_t i = options->percentiles[p], j, delta, count = (int64_t)n;
        char name[8] = {'p'};
        name[put_u(name, 1, (uint64_t)i)] = 0;
        if (n == 1) {
            /* statistics.quantiles wants two data points. */
            line(&o, name, "-");
            continue;
        }
        den = scale;
        {
            if (options->inclusive) {
                j = i * (count - 1) / 100;
                delta = i * (count - 1) % 100;
                j += 1; /* data[j - 1] and data[j] below */
            } else {
                j = i * (count + 1) / 100;
                j = j < 1 ? 1 : j > count - 1 ? count - 1 : j;
                delta = i * (count + 1) - j * 100;
            }
            from_value(values[index[j - 1]], &x);
            times_small(&x, 100 - delta);
            from_value(values[index[j]], &t);
            times_small(&t, delta);
            (void)bn_add(&x, &x, &t);
            times_small(&den, 100);
        }
        fraction_text(&x, &den, d, text);
        line(&o, name, text);
    }
    return o.ok;
}
