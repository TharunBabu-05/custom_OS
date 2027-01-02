/* numfmt (task 694); see numfmt.h. Values are exact fractions n / d. The
 * steps and messages follow coreutils 9.0 src/numfmt.c: simple_strtod_human
 * for input, prepare_padded_number and double_to_human for output. */
#include "numfmt.h"
#include "bigint.h"

void *memcpy(void *, const void *, size_t);

enum { MAX_UNSCALED_DIGITS = 18, MAX_ACCEPTABLE_DIGITS = 27, TEXT_BYTES = NF_OUTPUT_BYTES - 64 };

static const char suffixes[] = "KMGTPEZY";

struct fraction {
    struct bn n, d;
};

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

void nf_defaults(struct nf_options *o)
{
    o->from = o->to = NF_NONE;
    o->round = NF_FROM_ZERO;
    o->padding = 0;
    o->suffix = NULL;
    o->from_unit = o->to_unit = 1;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool nf_scale_name(const char *name, bool input, enum nf_scale *scale)
{
    static const char *const names[] = {"none", "si", "iec", "iec-i", "auto"};
    for (unsigned i = 0; i < (input ? 5u : 4u); ++i) {
        if (same(name, names[i])) {
            *scale = (enum nf_scale)i;
            return true;
        }
    }
    return false;
}

bool nf_round_name(const char *name, enum nf_round *round)
{
    static const char *const names[] = {"up", "down", "from-zero", "towards-zero", "nearest"};
    for (unsigned i = 0; i < 5; ++i) {
        if (same(name, names[i])) {
            *round = (enum nf_round)i;
            return true;
        }
    }
    return false;
}

/* Arithmetic ---------------------------------------------------------------- */

static void times_small(struct bn *a, uint64_t factor)
{
    static struct bn f, t;
    bn_set_u64(&f, factor);
    (void)bn_mul(&t, a, &f);
    *a = t;
}

static void times_power(struct bn *a, uint64_t base, unsigned exponent)
{
    while (exponent--) { times_small(a, base); }
}

/* |f| >= limit? */
static bool at_least(const struct fraction *f, uint64_t limit)
{
    static struct bn a, b;
    a = f->n;
    a.negative = false;
    b = f->d;
    times_small(&b, limit);
    return bn_compare(&a, &b) >= 0;
}

/* n / d rounded to an integer: the five --round modes, and half to even
 * (mode -1) as printf rounds. */
static void round_to_integer(const struct fraction *f, int mode, struct bn *out)
{
    static struct bn rest, twice, one, magnitude;
    (void)bn_divmod(out, &rest, &f->n, &f->d);
    if (!rest.used) { return; }
    bool negative = f->n.negative;
    bool away;
    if (mode == NF_TOWARDS_ZERO) {
        away = false;
    } else if (mode == NF_FROM_ZERO) {
        away = true;
    } else if (mode == NF_UP) {
        away = !negative;
    } else if (mode == NF_DOWN) {
        away = negative;
    } else {
        magnitude = rest;
        magnitude.negative = false;
        (void)bn_add(&twice, &magnitude, &magnitude);
        int side = bn_compare(&twice, &f->d);
        away = side > 0 || (side == 0 && (mode == NF_NEAREST || (out->used && (out->limb[0] & 1))));
    }
    if (away) {
        bn_set_u64(&one, 1);
        one.negative = negative;
        (void)bn_add(out, out, &one);
    }
}

/* printf("%.*f", decimals, f), rounding half to even. */
static size_t fixed(const struct fraction *f, unsigned decimals, char *out)
{
    static struct fraction scaled;
    static struct bn r;
    scaled = *f;
    times_power(&scaled.n, 10, decimals);
    round_to_integer(&scaled, -1, &r);
    size_t n = 0;
    if (f->n.negative) { out[n++] = '-'; }
    r.negative = false;
    char digits[96];
    size_t count = bn_format(&r, 10, digits, sizeof(digits));
    size_t whole = count > decimals ? count - decimals : 0;
    if (!whole) { out[n++] = '0'; }
    for (size_t i = 0; i < whole; ++i) { out[n++] = digits[i]; }
    if (decimals) {
        out[n++] = '.';
        for (size_t i = count; i < decimals; ++i) { out[n++] = '0'; }
        for (size_t i = whole; i < count; ++i) { out[n++] = digits[i]; }
    }
    out[n] = 0;
    return n;
}

/* printf("%Lg", f): six significant digits, for the error messages. */
static size_t general(const struct fraction *f, char *out)
{
    static struct fraction s;
    static struct bn r;
    if (!f->n.used) {
        out[0] = '0';
        out[1] = 0;
        return 1;
    }
    int k = 1; /* 10^(k-1) <= |f| < 10^k */
    s = *f;
    s.n.negative = false;
    while (at_least(&s, 10)) {
        times_small(&s.d, 10);
        ++k;
    }
    while (!at_least(&s, 1)) {
        times_small(&s.n, 10);
        --k;
    }
    /* s is now in [1, 10): round it to six digits. */
    times_power(&s.n, 10, 5);
    round_to_integer(&s, -1, &r);
    char digits[16];
    size_t count = bn_format(&r, 10, digits, sizeof(digits));
    if (count > 6) {
        ++k;
        count = 6;
    }
    while (count > 1 && digits[count - 1] == '0') { --count; }
    size_t n = 0;
    if (f->n.negative) { out[n++] = '-'; }
    int exponent = k - 1;
    if (exponent < -4 || exponent >= 6) {
        out[n++] = digits[0];
        if (count > 1) { out[n++] = '.'; }
        for (size_t i = 1; i < count; ++i) { out[n++] = digits[i]; }
        out[n++] = 'e';
        out[n++] = exponent < 0 ? '-' : '+';
        unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
        if (e >= 100) { out[n++] = (char)('0' + e / 100); }
        out[n++] = (char)('0' + e / 10 % 10);
        out[n++] = (char)('0' + e % 10);
    } else if (exponent < 0) {
        out[n++] = '0';
        out[n++] = '.';
        for (int i = -1; i > exponent; --i) { out[n++] = '0'; }
        for (size_t i = 0; i < count; ++i) { out[n++] = digits[i]; }
    } else {
        for (int i = 0; i <= exponent; ++i) { out[n++] = (size_t)i < count ? digits[i] : '0'; }
        if ((size_t)exponent + 1 < count) {
            out[n++] = '.';
            for (size_t i = (size_t)exponent + 1; i < count; ++i) { out[n++] = digits[i]; }
        }
    }
    out[n] = 0;
    return n;
}

/* Messages ------------------------------------------------------------------ */

static size_t append(char *out, size_t n, const char *s)
{
    while (*s && n < NF_OUTPUT_BYTES - 1) { out[n++] = *s++; }
    out[n] = 0;
    return n;
}

static enum nf_status message(char *out, const char *before, const char *quoted, const char *after)
{
    size_t n = append(out, 0, before);
    n = append(out, n, "'");
    n = append(out, n, quoted);
    n = append(out, n, "'");
    (void)append(out, n, after);
    return NF_INVALID;
}

/* Digits of one part of the number, as simple_strtod_int reads them. */
static int read_digits(const char *s, size_t *at, struct bn *value, unsigned *count)
{
    unsigned significant = 0;
    bool found = false;
    bn_set_u64(value, 0);
    *count = 0;
    for (; s[*at] >= '0' && s[*at] <= '9'; ++*at) {
        unsigned digit = (unsigned)(s[*at] - '0');
        found = true;
        if (value->used || digit) { ++significant; }
        if (significant > MAX_ACCEPTABLE_DIGITS) { return 2; }
        times_small(value, 10);
        static struct bn d;
        bn_set_u64(&d, digit);
        (void)bn_add(value, value, &d);
        ++*count;
    }
    return found || s[*at] == '.' ? 0 : 1;
}

enum nf_status nf_convert(const struct nf_options *o, const char *field, size_t bytes, char *out)
{
    static struct fraction v;
    static struct bn fraction_part;
    char text[TEXT_BYTES + 1];
    out[0] = 0;
    if (bytes > TEXT_BYTES) { bytes = TEXT_BYTES; }
    memcpy(text, field, bytes);
    text[bytes] = 0;
    /* The output suffix is removed from the input first, then blanks. */
    size_t suffix = o->suffix ? length_of(o->suffix) : 0;
    if (suffix && bytes > suffix && same(text + bytes - suffix, o->suffix)) {
        bytes -= suffix;
        text[bytes] = 0;
    }
    size_t start = 0;
    while (blank(text[start])) { ++start; }
    size_t width = o->padding ? (size_t)(o->padding < 0 ? -o->padding : o->padding) : start ? bytes : 0;
    const char *s = text + start;
    size_t at = 0;
    bool negative = s[at] == '-';
    at += negative;
    unsigned count, precision = 0;
    int e = read_digits(s, &at, &v.n, &count);
    bn_set_u64(&v.d, 1);
    if (!e && s[at] == '.') {
        ++at;
        if (s[at] == '-') {
            e = 1;
        } else {
            e = read_digits(s, &at, &fraction_part, &precision);
            times_power(&v.n, 10, precision);
            times_power(&v.d, 10, precision);
            (void)bn_add(&v.n, &v.n, &fraction_part);
        }
    }
    if (e == 2) { return message(out, "value too large to be converted: ", s, ""); }
    if (e) { return message(out, "invalid number: ", s, ""); }
    v.n.negative = negative && v.n.used;
    while (blank(s[at])) { ++at; }
    if (s[at]) {
        const char *letter = suffixes;
        while (*letter && *letter != s[at]) { ++letter; }
        if (!*letter) { return message(out, "invalid suffix in input: ", s, ""); }
        if (o->from == NF_NONE) { return message(out, "rejecting suffix in input: ", s, " (consider using --from)"); }
        unsigned power = (unsigned)(letter - suffixes) + 1;
        uint64_t base = o->from == NF_SI || o->from == NF_AUTO ? 1000 : 1024;
        ++at;
        if (o->from == NF_AUTO && s[at] == 'i') {
            base = 1024;
            ++at;
        }
        if (o->from == NF_IEC_I) {
            if (s[at] != 'i') { return message(out, "missing 'i' suffix in input: ", s, " (e.g Ki/Mi/Gi)"); }
            ++at;
        }
        precision = 0;
        times_power(&v.n, base, power);
        if (s[at]) {
            size_t n = append(out, 0, "invalid suffix in input '");
            n = append(out, n, s);
            n = append(out, n, "': '");
            n = append(out, n, s + at);
            (void)append(out, n, "'");
            return NF_INVALID;
        }
    }
    times_small(&v.n, o->from_unit);
    times_small(&v.d, o->to_unit);
    /* prepare_padded_number: x is the number of integer digits less one. */
    static struct fraction scan;
    scan = v;
    unsigned x = 0;
    while (at_least(&scan, 10)) {
        times_small(&scan.d, 10);
        ++x;
    }
    char number[NF_OUTPUT_BYTES];
    if (o->to == NF_NONE && x + precision > MAX_UNSCALED_DIGITS) {
        general(&v, number);
        if (!precision) { return message(out, "value too large to be printed: ", number, " (consider using --to)"); }
        char both[NF_OUTPUT_BYTES];
        size_t n = append(both, 0, number);
        n = append(both, n, "/");
        char digits[4] = {(char)('0' + precision / 10), (char)('0' + precision % 10), 0};
        (void)append(both, n, precision >= 10 ? digits : digits + 1);
        return message(out, "value/precision too large to be printed: ", both, " (consider using --to)");
    }
    if (x > MAX_ACCEPTABLE_DIGITS - 1) {
        general(&v, number);
        return message(out, "value too large to be printed: ", number, " (cannot handle values > 999Y)");
    }
    static struct bn r;
    size_t n;
    if (o->to == NF_NONE) {
        /* Round at the input's decimals, then print exactly. */
        times_power(&v.n, 10, precision);
        round_to_integer(&v, o->round, &r);
        v.n = r;
        bn_set_u64(&v.d, 1);
        times_power(&v.d, 10, precision);
        n = fixed(&v, precision, number);
    } else {
        uint64_t base = o->to == NF_SI ? 1000 : 1024;
        unsigned power = 0;
        static struct fraction original;
        original = v;
        while (at_least(&v, base)) {
            times_small(&v.d, base);
            ++power;
        }
        unsigned adjust = at_least(&v, 10) ? 0 : 1;
        times_power(&v.n, 10, adjust);
        round_to_integer(&v, o->round, &r);
        v.n = r;
        bn_set_u64(&v.d, 1);
        times_power(&v.d, 10, adjust);
        if (at_least(&v, base)) {
            times_small(&v.d, base);
            ++power;
        }
        if (power > 8) {
            /* 999.5Y and up: GNU's long double has already rounded such a
             * value to 1e27 and refuses it above, so refuse it here too. */
            general(&original, number);
            return message(out, "value too large to be printed: ", number, " (cannot handle values > 999Y)");
        }
        bool point = v.n.used && !at_least(&v, 10) && power > 0;
        n = fixed(&v, point, number);
        if (power) {
            number[n++] = suffixes[power - 1];
            if (o->to == NF_IEC_I) { number[n++] = 'i'; }
            number[n] = 0;
        }
    }
    if (o->suffix) { n = append(number, n, o->suffix); }
    size_t pad = width > n ? width - n : 0, k = 0;
    if (o->padding >= 0) {
        while (pad--) { out[k++] = ' '; }
        pad = 0;
    }
    k = append(out, k, number);
    while (pad--) { out[k++] = ' '; }
    out[k] = 0;
    return NF_OK;
}

enum nf_status nf_line(
    const struct nf_options *o, const char *line, size_t bytes, nf_write write, void *context,
    char error[NF_OUTPUT_BYTES])
{
    size_t end = 0;
    while (end < bytes && blank(line[end])) { ++end; }
    while (end < bytes && !blank(line[end])) { ++end; }
    char out[NF_OUTPUT_BYTES];
    if (nf_convert(o, line, end, out) != NF_OK) {
        memcpy(error, out, NF_OUTPUT_BYTES);
        return NF_INVALID;
    }
    error[0] = 0;
    if (!write(context, out, length_of(out)) || !write(context, line + end, bytes - end) || !write(context, "\n", 1)) {
        return NF_INVALID;
    }
    return NF_OK;
}
