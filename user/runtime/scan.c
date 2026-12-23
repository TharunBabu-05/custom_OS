#include "libc.h"
#include <limits.h>

enum length { BYTE, SHORT, INT, LONG, LLONG };

static int digit(unsigned ch)
{
    if (ch >= '0' && ch <= '9') { return (int)(ch - '0'); }
    ch |= 32;
    return ch >= 'a' && ch <= 'f' ? (int)(ch - 'a' + 10) : -1;
}
static const char *integer(const char *in, size_t width, unsigned base, uint64_t *value)
{
    const char *s = in;
    bool negative = width && *s == '-';
    if (width && (*s == '-' || *s == '+')) {
        ++s;
        --width;
    }
    if ((!base || base == 16) && width >= 3 && s[0] == '0' && (s[1] | 32) == 'x' && digit((unsigned char)s[2]) >= 0) {
        s += 2;
        width -= 2;
        base = 16;
    }
    if (!base) { base = *s == '0' ? 8 : 10; }
    const char *first = s;
    uint64_t n = 0;
    while (width) {
        int d = digit((unsigned char)*s);
        if (d < 0 || (unsigned)d >= base) { break; }
        n = n > (UINT64_MAX - (unsigned)d) / base ? UINT64_MAX : n * base + (unsigned)d;
        ++s;
        --width;
    }
    if (s == first) { return in; }
    *value = negative ? 0 - n : n;
    return s;
}
static const char *floating(const char *in, size_t width, double *value)
{
    const char *s = in;
    bool negative = width && *s == '-';
    if (width && (*s == '-' || *s == '+')) {
        ++s;
        --width;
    }
    double n = 0, multiplier = 1;
    bool digits = false, dot = false;
    while (width) {
        if (*s == '.' && !dot) {
            dot = true;
            ++s;
            --width;
            continue;
        }
        if (!isdigit((unsigned char)*s)) { break; }
        unsigned d = (unsigned)(*s++ - '0');
        --width;
        digits = true;
        if (dot) {
            multiplier *= 0.1;
            n += d * multiplier;
        } else {
            n = n * 10 + d;
        }
    }
    if (!digits) { return in; }
    if (width >= 2 && (*s | 32) == 'e') {
        const char *exponent = s + 1;
        size_t room = width - 1;
        bool down = *exponent == '-';
        if (*exponent == '-' || *exponent == '+') {
            ++exponent;
            --room;
        }
        const char *begin = exponent;
        unsigned power = 0;
        while (room && isdigit((unsigned char)*exponent)) {
            if (power < 400) { power = 10 * power + (unsigned)(*exponent - '0'); }
            ++exponent;
            --room;
        }
        if (exponent != begin) {
            if (power > 400) { power = 400; }
            while (power--) { n *= down ? 0.1 : 10; }
            s = exponent;
        }
    }
    *value = negative ? -n : n;
    return s;
}

#define ASSIGN(TYPE, VAL) (*va_arg(args, TYPE *) = (TYPE)(VAL))
int vsscanf(const char *input, const char *format, va_list args)
{
    const char *s = input;
    int assigned = 0;
    while (*format) {
        unsigned ch = (unsigned char)*format++;
        if (isspace((int)ch)) {
            while (isspace((unsigned char)*s)) { ++s; }
            continue;
        }
        if (ch != '%' || *format == '%') {
            if (!*s) { return assigned ? assigned : EOF; }
            if ((unsigned char)*s != ch) { break; }
            ++s;
            if (ch == '%' && *format == '%') { ++format; }
            continue;
        }
        bool suppress = *format == '*';
        if (suppress) { ++format; }
        size_t width = 0;
        while (isdigit((unsigned char)*format)) {
            unsigned d = (unsigned)(*format++ - '0');
            width = width > (SIZE_MAX - d) / 10 ? SIZE_MAX : width * 10 + d;
        }
        enum length length = INT;
        if (*format == 'h') {
            ++format;
            length = SHORT;
            if (*format == 'h') {
                ++format;
                length = BYTE;
            }
        } else if (*format == 'l') {
            ++format;
            length = LONG;
            if (*format == 'l') {
                ++format;
                length = LLONG;
            }
        } else if (*format == 'z') {
            ++format;
            length = LONG;
        }
        ch = (unsigned char)*format++;
        if (!ch) { break; }
        if (ch != 'c' && ch != 'n') {
            while (isspace((unsigned char)*s)) { ++s; }
        }
        if (ch != 'n' && !*s) { return assigned ? assigned : EOF; }
        const char *end = s;
        if (ch == 's' || ch == 'c') {
            if (!width) { width = ch == 'c' ? 1 : SIZE_MAX; }
            while ((size_t)(end - s) < width && *end && (ch == 'c' || !isspace((unsigned char)*end))) { ++end; }
            if (end == s || (ch == 'c' && (size_t)(end - s) < width)) { break; }
            if (!suppress) {
                char *out = va_arg(args, char *);
                memcpy(out, s, (size_t)(end - s));
                if (ch == 's') { out[end - s] = 0; }
            }
        } else if (ch == 'f' || ch == 'F' || ch == 'g' || ch == 'G' || ch == 'e' || ch == 'E') {
            double value;
            end = floating(s, width ? width : SIZE_MAX, &value);
            if (end == s) { break; }
            if (!suppress) {
                if (length == LONG) {
                    ASSIGN(double, value);
                } else {
                    ASSIGN(float, value);
                }
            }
        } else {
            bool unsign = ch == 'u' || ch == 'x' || ch == 'X' || ch == 'o';
            if (!unsign && ch != 'd' && ch != 'i' && ch != 'n') { break; }
            uint64_t value = (uint64_t)(s - input);
            if (ch != 'n') {
                unsigned base = ch == 'i' ? 0 : ch == 'o' ? 8 : ch == 'x' || ch == 'X' ? 16 : 10;
                end = integer(s, width ? width : SIZE_MAX, base, &value);
                if (end == s) { break; }
            }
            if (!suppress) {
                if (unsign) {
                    switch (length) {
                        case BYTE: ASSIGN(unsigned char, value); break;
                        case SHORT: ASSIGN(unsigned short, value); break;
                        case INT: ASSIGN(unsigned, value); break;
                        case LONG: ASSIGN(unsigned long, value); break;
                        case LLONG: ASSIGN(unsigned long long, value); break;
                    }
                } else {
                    switch (length) {
                        case BYTE: ASSIGN(signed char, value); break;
                        case SHORT: ASSIGN(short, value); break;
                        case INT: ASSIGN(int, value); break;
                        case LONG: ASSIGN(long, value); break;
                        case LLONG: ASSIGN(long long, value); break;
                    }
                }
            }
        }
        s = end;
        if (!suppress && ch != 'n') { ++assigned; }
    }
    return assigned;
}
int sscanf(const char *input, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsscanf(input, format, args);
    va_end(args);
    return result;
}
