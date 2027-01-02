/* Engines of printf(1), seq(1) and xargs(1) (task 624); see shutil.h.
 * Integer and %f/%e output goes through the C library's snprintf, which
 * exists in OurOS user space and on the host. */
#include "shutil.h"

#if __STDC_HOSTED__
#include <stdio.h>
#include <stdlib.h>
#else
int snprintf(char *, size_t, const char *, ...);
long long strtoll(const char *, char **, int);
#endif

enum { FIELD_LIMIT = 512 };

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

struct pf {
    shutil_write out, diagnostics;
    void *context;
    int status;
    bool stop;
};

static bool put(struct pf *p, const char *data, size_t bytes)
{
    if (p->stop || !bytes || p->status == 2) { return p->status != 2; }
    if (!p->out(p->context, data, bytes)) {
        p->status = 2;
        return false;
    }
    return true;
}

static void complain(struct pf *p, const char *what, const char *argument)
{
    if (p->status == 0) { p->status = 1; }
    if (!p->diagnostics) { return; }
    p->diagnostics(p->context, "printf: ", 8);
    p->diagnostics(p->context, argument, length_of(argument));
    p->diagnostics(p->context, what, length_of(what));
}

/* Decodes the escape at s[0] == '\\' into out, returning the bytes used.
 * In a %b argument \0NNN is octal; in a format \NNN is. */
static size_t decode_escape(const char *s, bool argument, char out[2], size_t *produced, bool *stop)
{
    char e = s[1];
    *produced = 1;
    switch (e) {
        case 'a': out[0] = '\a'; return 2;
        case 'b': out[0] = '\b'; return 2;
        case 'f': out[0] = '\f'; return 2;
        case 'n': out[0] = '\n'; return 2;
        case 'r': out[0] = '\r'; return 2;
        case 't': out[0] = '\t'; return 2;
        case 'v': out[0] = '\v'; return 2;
        case '\\':
        case '"':
        case '\'': out[0] = e; return 2;
        case 'c':
            *stop = true;
            *produced = 0;
            return 2;
        default: break;
    }
    if (e >= '0' && e <= '7') {
        size_t at = 1, digits = 0;
        unsigned value = 0;
        if (argument && e == '0') { ++at; }
        while (digits < 3 && s[at] >= '0' && s[at] <= '7') {
            value = value * 8 + (unsigned)(s[at++] - '0');
            ++digits;
        }
        out[0] = (char)value;
        return at;
    }
    out[0] = '\\';
    if (!e) { return 1; }
    out[1] = e;
    *produced = 2;
    return 2;
}

static long long integer_argument(struct pf *p, const char *a)
{
    if (!a || !*a) { return 0; }
    if (a[0] == '\'' || a[0] == '"') { return (unsigned char)a[1]; }
    char *end;
    long long value = strtoll(a, &end, 0);
    if (end == a || *end) { complain(p, ": invalid number\n", a); }
    return value;
}

static double power10(int exponent)
{
    double r = 1, base = exponent < 0 ? 0.1 : 10;
    for (int i = exponent < 0 ? -exponent : exponent; i > 0; --i) { r *= base; }
    return r;
}

static double double_argument(struct pf *p, const char *a)
{
    if (!a || !*a) { return 0; }
    if (a[0] == '\'' || a[0] == '"') { return (unsigned char)a[1]; }
    const char *s = a;
    bool negative = *s == '-';
    if (*s == '-' || *s == '+') { ++s; }
    double value = 0;
    bool digits = false;
    while (*s >= '0' && *s <= '9') {
        value = value * 10 + (*s++ - '0');
        digits = true;
    }
    if (*s == '.') {
        double scale = 0.1;
        for (++s; *s >= '0' && *s <= '9'; ++s) {
            value += (*s - '0') * scale;
            scale /= 10;
            digits = true;
        }
    }
    if (digits && (*s == 'e' || *s == 'E')) {
        const char *e = s + 1;
        bool minus = *e == '-';
        if (*e == '-' || *e == '+') { ++e; }
        if (*e >= '0' && *e <= '9') {
            int exponent = 0;
            while (*e >= '0' && *e <= '9') {
                if (exponent < 400) { exponent = exponent * 10 + (*e - '0'); }
                ++e;
            }
            value *= power10(minus ? -exponent : exponent);
            s = e;
        }
    }
    if (!digits || *s) { complain(p, ": invalid number\n", a); }
    return negative ? -value : value;
}

struct spec {
    bool left, plus, space, alternate, zero;
    int width, precision;
    char conversion;
};

static bool pad(struct pf *p, const struct spec *sp, const char *body, size_t bytes)
{
    static const char spaces[] = "                                ";
    size_t fill = sp->width > 0 && (size_t)sp->width > bytes ? (size_t)sp->width - bytes : 0;
    if (!sp->left) {
        for (; fill; fill -= fill < 32 ? fill : 32) {
            if (!put(p, spaces, fill < 32 ? fill : 32)) { return false; }
        }
    }
    if (!put(p, body, bytes)) { return false; }
    for (; fill; fill -= fill < 32 ? fill : 32) {
        if (!put(p, spaces, fill < 32 ? fill : 32)) { return false; }
    }
    return true;
}

/* The conversion through snprintf: flags, width and precision written out. */
static void make_format(char *out, const struct spec *sp, const char *length, char conversion)
{
    size_t n = 0;
    out[n++] = '%';
    if (sp->left) { out[n++] = '-'; }
    if (sp->plus) { out[n++] = '+'; }
    if (sp->space) { out[n++] = ' '; }
    if (sp->alternate) { out[n++] = '#'; }
    if (sp->zero) { out[n++] = '0'; }
    char digits[12];
    if (sp->width > 0) {
        int w = sp->width, d = 0;
        do {
            digits[d++] = (char)('0' + w % 10);
            w /= 10;
        } while (w);
        while (d) { out[n++] = digits[--d]; }
    }
    if (sp->precision >= 0) {
        out[n++] = '.';
        int w = sp->precision, d = 0;
        do {
            digits[d++] = (char)('0' + w % 10);
            w /= 10;
        } while (w);
        while (d) { out[n++] = digits[--d]; }
    }
    while (*length) { out[n++] = *length++; }
    out[n++] = conversion;
    out[n] = 0;
}

/* %g: %e when the exponent is below -4 or at least the precision, else %f,
 * then trailing zeros removed unless the # flag is given. */
static bool general(struct pf *p, const struct spec *sp, double value)
{
    int precision = sp->precision < 0 ? 6 : sp->precision ? sp->precision : 1;
    char e_text[FIELD_LIMIT + 64], body[FIELD_LIMIT + 64];
    snprintf(e_text, sizeof(e_text), "%.*e", precision - 1, value);
    const char *e = e_text;
    while (*e && *e != 'e') { ++e; }
    int exponent = 0;
    if (*e) {
        const char *x = e + 1;
        bool minus = *x == '-';
        if (*x == '-' || *x == '+') { ++x; }
        while (*x >= '0' && *x <= '9') { exponent = exponent * 10 + (*x++ - '0'); }
        if (minus) { exponent = -exponent; }
    }
    bool exponential = exponent < -4 || exponent >= precision;
    if (exponential) {
        snprintf(body, sizeof(body), "%.*e", precision - 1, value);
    } else {
        snprintf(body, sizeof(body), "%.*f", precision - 1 - exponent, value);
    }
    size_t n = length_of(body);
    if (!sp->alternate) {
        size_t mantissa_end = n;
        for (size_t i = 0; i < n; ++i) {
            if (body[i] == 'e') { mantissa_end = i; }
        }
        bool dot = false;
        for (size_t i = 0; i < mantissa_end; ++i) { dot = dot || body[i] == '.'; }
        if (dot) {
            size_t cut = mantissa_end;
            while (cut && body[cut - 1] == '0') { --cut; }
            if (cut && body[cut - 1] == '.') { --cut; }
            for (size_t i = mantissa_end; i <= n; ++i) { body[cut + i - mantissa_end] = body[i]; }
            n = length_of(body);
        }
    }
    if (sp->conversion == 'G') {
        for (size_t i = 0; i < n; ++i) {
            if (body[i] == 'e') { body[i] = 'E'; }
        }
    }
    char signed_body[FIELD_LIMIT + 66];
    size_t m = 0;
    if (body[0] != '-' && (sp->plus || sp->space)) { signed_body[m++] = sp->plus ? '+' : ' '; }
    for (size_t i = 0; i <= n; ++i) { signed_body[m + i] = body[i]; }
    m += n;
    if (sp->zero && !sp->left && sp->width > 0 && (size_t)sp->width > m) {
        size_t sign = signed_body[0] == '-' || signed_body[0] == '+' || signed_body[0] == ' ';
        size_t zeros = (size_t)sp->width - m;
        for (size_t i = m + 1; i-- > sign;) { signed_body[i + zeros] = signed_body[i]; }
        for (size_t i = 0; i < zeros; ++i) { signed_body[sign + i] = '0'; }
        m += zeros;
    }
    return pad(p, sp, signed_body, m);
}

static int clamp(long long value)
{ return value > FIELD_LIMIT ? FIELD_LIMIT : value < -FIELD_LIMIT ? -FIELD_LIMIT : (int)value; }

static bool convert(struct pf *p, struct spec *sp, const char *arg)
{
    char format[48], text[FIELD_LIMIT + 400];
    switch (sp->conversion) {
        case 'd':
        case 'i':
            make_format(format, sp, "ll", 'd');
            snprintf(text, sizeof(text), format, integer_argument(p, arg));
            return put(p, text, length_of(text));
        case 'u':
        case 'o':
        case 'x':
        case 'X':
            make_format(format, sp, "ll", sp->conversion);
            snprintf(text, sizeof(text), format, (unsigned long long)integer_argument(p, arg));
            return put(p, text, length_of(text));
        case 'e':
        case 'E':
        case 'f':
        case 'F':
            make_format(format, sp, "", sp->conversion);
            snprintf(text, sizeof(text), format, double_argument(p, arg));
            return put(p, text, length_of(text));
        case 'g':
        case 'G': return general(p, sp, double_argument(p, arg));
        case 'c': return pad(p, sp, arg ? arg : "", arg && *arg ? 1 : 0);
        case 's': {
            const char *s = arg ? arg : "";
            size_t n = length_of(s);
            if (sp->precision >= 0 && (size_t)sp->precision < n) { n = (size_t)sp->precision; }
            return pad(p, sp, s, n);
        }
        default: { /* 'b' */
            static char expanded[4096];
            size_t n = 0;
            bool stop = false;
            for (const char *s = arg ? arg : ""; *s && !stop && n + 2 < sizeof(expanded);) {
                if (*s != '\\') {
                    expanded[n++] = *s++;
                    continue;
                }
                size_t produced;
                s += decode_escape(s, true, expanded + n, &produced, &stop);
                n += produced;
            }
            if (sp->precision >= 0 && (size_t)sp->precision < n) { n = (size_t)sp->precision; }
            bool ok = pad(p, sp, expanded, n);
            if (stop) { p->stop = true; }
            return ok;
        }
    }
}

int shutil_printf(
    const char *format, const char *const *args, unsigned count, shutil_write out, void *context,
    shutil_write diagnostics)
{
    struct pf p = {.out = out, .diagnostics = diagnostics, .context = context};
    unsigned used = 0;
    for (;;) {
        unsigned before = used;
        for (const char *f = format; *f && !p.stop && p.status != 2;) {
            if (*f == '\\') {
                char decoded[2];
                size_t produced;
                f += decode_escape(f, false, decoded, &produced, &p.stop);
                if (!p.stop) { put(&p, decoded, produced); }
                continue;
            }
            if (*f != '%') {
                const char *run = f;
                while (*f && *f != '%' && *f != '\\') { ++f; }
                put(&p, run, (size_t)(f - run));
                continue;
            }
            if (f[1] == '%') {
                put(&p, "%", 1);
                f += 2;
                continue;
            }
            struct spec sp = {.precision = -1};
            for (++f;; ++f) {
                if (*f == '-') {
                    sp.left = true;
                } else if (*f == '+') {
                    sp.plus = true;
                } else if (*f == ' ') {
                    sp.space = true;
                } else if (*f == '#') {
                    sp.alternate = true;
                } else if (*f == '0') {
                    sp.zero = true;
                } else {
                    break;
                }
            }
            if (*f == '*') {
                long long w = integer_argument(&p, used < count ? args[used++] : NULL);
                if (w < 0) {
                    sp.left = true;
                    w = -w;
                }
                sp.width = clamp(w);
                ++f;
            } else {
                long long w = 0;
                while (*f >= '0' && *f <= '9') {
                    w = w * 10 + (*f++ - '0');
                    if (w > FIELD_LIMIT) { w = FIELD_LIMIT; }
                }
                sp.width = (int)w;
            }
            if (*f == '.') {
                ++f;
                if (*f == '*') {
                    long long w = integer_argument(&p, used < count ? args[used++] : NULL);
                    sp.precision = w < 0 ? -1 : clamp(w);
                    ++f;
                } else {
                    long long w = 0;
                    while (*f >= '0' && *f <= '9') {
                        w = w * 10 + (*f++ - '0');
                        if (w > FIELD_LIMIT) { w = FIELD_LIMIT; }
                    }
                    sp.precision = (int)w;
                }
            }
            sp.conversion = *f;
            const char *known = "diouxXcsbeEfFgG";
            bool valid = false;
            for (const char *k = known; *k && !valid; ++k) { valid = *k == sp.conversion; }
            if (!sp.conversion || !valid) {
                if (diagnostics) { diagnostics(context, "printf: invalid conversion\n", 27); }
                return 2;
            }
            ++f;
            convert(&p, &sp, used < count ? args[used++] : NULL);
        }
        if (p.stop || p.status == 2 || used >= count || used == before) { break; }
    }
    return p.status;
}

/* seq ------------------------------------------------------------------- */

enum { SEQ_FRACTION_MAX = 9 };
static const int64_t SEQ_LIMIT = INT64_C(1000000000000000000);

static bool parse_fixed(const char *s, int64_t *mantissa, int *fraction)
{
    bool negative = *s == '-';
    if (*s == '-' || *s == '+') { ++s; }
    int64_t value = 0;
    int digits = 0, frac = 0;
    while (*s >= '0' && *s <= '9') {
        if (value > SEQ_LIMIT / 10) { return false; }
        value = value * 10 + (*s++ - '0');
        ++digits;
    }
    if (*s == '.') {
        for (++s; *s >= '0' && *s <= '9'; ++s) {
            if (frac == SEQ_FRACTION_MAX || value > SEQ_LIMIT / 10) { return false; }
            value = value * 10 + (*s - '0');
            ++frac;
            ++digits;
        }
    }
    if (!digits || *s) { return false; }
    *mantissa = negative ? -value : value;
    *fraction = frac;
    return true;
}

static bool scale_to(int64_t *value, int from, int to)
{
    for (int i = from; i < to; ++i) {
        if (*value > SEQ_LIMIT / 10 || *value < -SEQ_LIMIT / 10) { return false; }
        *value *= 10;
    }
    return true;
}

static size_t format_fixed(char *out, int64_t value, int fraction, size_t width)
{
    char digits[40];
    size_t n = 0;
    uint64_t magnitude = value < 0 ? (uint64_t)-(value + 1) + 1 : (uint64_t)value;
    int written = 0;
    do {
        digits[n++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
        if (++written == fraction) { digits[n++] = '.'; }
    } while (magnitude || written <= fraction);
    size_t at = 0;
    if (value < 0) { out[at++] = '-'; }
    size_t body = n + at;
    for (; body < width; ++body) { out[at++] = '0'; }
    while (n) { out[at++] = digits[--n]; }
    out[at] = 0;
    return at;
}

int shutil_seq(
    const char *first, const char *increment, const char *last, const char *separator, bool pad_width, shutil_write out,
    void *context)
{
    int64_t a, step = 1, z;
    int fa, fs = 0, fz;
    if (!parse_fixed(first, &a, &fa) || (increment && !parse_fixed(increment, &step, &fs)) ||
        !parse_fixed(last, &z, &fz)) {
        return 1;
    }
    int fraction = fa > fs ? fa : fs;
    if (fz > fraction) { fraction = fz; }
    if (!scale_to(&a, fa, fraction) || !scale_to(&step, fs, fraction) || !scale_to(&z, fz, fraction) || !step) {
        return 1;
    }
    char text[48];
    size_t width = 0;
    if (pad_width) {
        size_t wa = format_fixed(text, a, fraction, 0), wz = format_fixed(text, z, fraction, 0);
        width = wa > wz ? wa : wz;
    }
    size_t separator_bytes = length_of(separator);
    bool any = false;
    for (int64_t v = a; step > 0 ? v <= z : v >= z;) {
        if (any && !out(context, separator, separator_bytes)) { return 2; }
        size_t n = format_fixed(text, v, fraction, width);
        if (!out(context, text, n)) { return 2; }
        any = true;
        if ((step > 0 && v > SEQ_LIMIT - step) || (step < 0 && v < -SEQ_LIMIT - step)) { break; }
        v += step;
    }
    return any && !out(context, "\n", 1) ? 2 : 0;
}

/* xargs ----------------------------------------------------------------- */

int shutil_xargs_next(enum shutil_xargs_mode mode, shutil_getc next, void *context, char *item, size_t capacity)
{
    size_t n = 0;
    int c;
    if (mode == XARGS_NUL) {
        while ((c = next(context)) >= 0 && c != 0) {
            if (n + 1 >= capacity) { return -1; }
            item[n++] = (char)c;
        }
        item[n] = 0;
        return c < 0 && !n ? 0 : 1;
    }
    if (mode == XARGS_LINES) {
        for (;;) {
            while ((c = next(context)) == ' ' || c == '\t') {}
            if (c < 0) { return 0; }
            if (c != '\n') { break; }
        }
        do {
            if (n + 1 >= capacity) { return -1; }
            item[n++] = (char)c;
        } while ((c = next(context)) >= 0 && c != '\n');
        item[n] = 0;
        return 1;
    }
    while ((c = next(context)) == ' ' || c == '\t' || c == '\n') {}
    if (c < 0) { return 0; }
    char quote = 0;
    for (; c >= 0; c = next(context)) {
        if (!quote && (c == ' ' || c == '\t' || c == '\n')) { break; }
        if (quote && c == '\n') { return -1; }
        if (!quote && (c == '\'' || c == '"')) {
            quote = (char)c;
            continue;
        }
        if (quote && c == quote) {
            quote = 0;
            continue;
        }
        if (!quote && c == '\\') {
            c = next(context);
            if (c < 0) { break; }
        }
        if (n + 1 >= capacity) { return -1; }
        item[n++] = (char)c;
    }
    if (quote) { return -1; }
    item[n] = 0;
    return 1;
}
