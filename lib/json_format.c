/* jfmt (task 692); see json_format.h. The reader mirrors CPython's
 * Modules/_json.c scanner so that errors carry Python's messages and
 * positions. Floats are converted exactly with lib/bigint.c: decimal to the
 * nearest binary64 (ties to even), then the shortest decimal that reads back
 * to it, as Python's repr does. No floating point is used. */
#include "json_format.h"
#include "bigint.h"

void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);

static const char too_large[] = "Document too large";

static bool digit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool space(unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* Numbers ------------------------------------------------------------------ */

/* Significant digits kept from a decimal: 767 can matter when rounding to
 * binary64, and a nonzero digit dropped after them becomes a final '1'. */
enum { KEEP_DIGITS = 800 };

struct decimal {
    char digits[KEEP_DIGITS + 1];
    unsigned count;
    int point; /* the value is 0.DIGITS times 10^point */
    bool negative;
};

static void read_decimal(const char *s, size_t n, struct decimal *d)
{
    size_t i = 0;
    d->count = 0;
    d->point = 0;
    d->negative = n && s[0] == '-';
    i += d->negative;
    bool sticky = false, fraction = false;
    for (; i < n && (digit((unsigned char)s[i]) || s[i] == '.'); ++i) {
        if (s[i] == '.') {
            fraction = true;
            continue;
        }
        if (!d->count && s[i] == '0') {
            d->point -= fraction;
            continue;
        }
        if (d->count < KEEP_DIGITS) {
            d->digits[d->count++] = s[i];
        } else {
            sticky |= s[i] != '0';
        }
        d->point += !fraction;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        bool minus = ++i < n && s[i] == '-';
        i += i < n && (s[i] == '-' || s[i] == '+');
        long exponent = 0;
        for (; i < n && digit((unsigned char)s[i]); ++i) {
            if (exponent < 100000000) { exponent = exponent * 10 + (s[i] - '0'); }
        }
        d->point += (int)(minus ? -exponent : exponent);
    }
    if (sticky) {
        d->digits[d->count++] = '1';
    } else {
        while (d->count && d->digits[d->count - 1] == '0') { --d->count; }
    }
    if (!d->count) { d->point = 0; }
}

static unsigned bit_length(const struct bn *n)
{
    if (!n->used) { return 0; }
    return 32 * (n->used - 1) + 32 - (unsigned)__builtin_clz(n->limb[n->used - 1]);
}

/* n *= 2^bits. Every value here fits: the largest is about 2^3800. */
static void shift_left(struct bn *n, unsigned bits)
{
    if (!n->used) { return; }
    unsigned words = bits / 32, rest = bits % 32;
    uint32_t carry = 0;
    if (rest) {
        for (unsigned i = 0; i < n->used; ++i) {
            uint32_t v = n->limb[i];
            n->limb[i] = v << rest | carry;
            carry = v >> (32 - rest);
        }
        if (carry) { n->limb[n->used++] = carry; }
    }
    if (words) {
        for (unsigned i = n->used; i-- > 0;) { n->limb[i + words] = n->limb[i]; }
        memset(n->limb, 0, words * sizeof(n->limb[0]));
        n->used += words;
    }
}

static void power_of_ten(struct bn *r, unsigned e)
{
    static struct bn ten, exponent;
    bn_set_u64(&ten, 10);
    bn_set_u64(&exponent, e);
    (void)bn_pow(r, &ten, &exponent);
}

/* n *= 10^e */
static void scale_ten(struct bn *n, unsigned e)
{
    static struct bn p, t;
    if (!e) { return; }
    power_of_ten(&p, e);
    (void)bn_mul(&t, n, &p);
    *n = t;
}

static uint64_t low_u64(const struct bn *n)
{ return n->used ? n->limb[0] | (n->used > 1 ? (uint64_t)n->limb[1] << 32 : 0) : 0; }

/* The nearest binary64 value mantissa * 2^exponent, ties to even: 0 for
 * zero, 1 for a finite value and 2 for an overflow. */
static int to_binary(const struct decimal *d, uint64_t *mantissa, int *exponent)
{
    static struct bn num, den, q, r, t;
    /* Below 10^-324 is under half the least subnormal; 10^309 overflows. */
    if (!d->count || d->point <= -324) { return 0; }
    if (d->point >= 310) { return 2; }
    int e10 = d->point - (int)d->count;
    (void)bn_parse(&num, d->digits, d->count, 10);
    bn_set_u64(&den, 1);
    if (e10 >= 0) {
        scale_ten(&num, (unsigned)e10);
    } else {
        power_of_ten(&den, (unsigned)-e10);
    }
    /* f is floor(log2(num / den)). */
    int f = (int)bit_length(&num) - (int)bit_length(&den);
    if (f >= 0) {
        t = den;
        shift_left(&t, (unsigned)f);
        f -= bn_compare(&num, &t) < 0;
    } else {
        t = num;
        shift_left(&t, (unsigned)-f);
        f -= bn_compare(&t, &den) < 0;
    }
    /* The quotient num / (den * 2^e2) has 53 bits, or fewer below normal. */
    int e2 = f - 52 < -1074 ? -1074 : f - 52;
    if (e2 >= 0) {
        t = den;
        shift_left(&t, (unsigned)e2);
        (void)bn_divmod(&q, &r, &num, &t);
    } else {
        t = num;
        shift_left(&t, (unsigned)-e2);
        (void)bn_divmod(&q, &r, &t, &den);
        t = den;
    }
    uint64_t m = low_u64(&q);
    shift_left(&r, 1);
    int half = bn_compare(&r, &t);
    if (half > 0 || (half == 0 && (m & 1))) { ++m; }
    if (m == UINT64_C(1) << 53) {
        m >>= 1;
        ++e2;
    }
    if (!m) { return 0; }
    if (e2 > 971) { return 2; }
    *mantissa = m;
    *exponent = e2;
    return 1;
}

static int floor_div(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

/* Is the value r / s at least 10^k? */
static bool at_least_ten(const struct bn *r, const struct bn *s, int k)
{
    static struct bn a, b;
    a = *r;
    b = *s;
    if (k >= 0) {
        scale_ten(&b, (unsigned)k);
    } else {
        scale_ten(&a, (unsigned)-k);
    }
    return bn_compare(&a, &b) >= 0;
}

/* The shortest digits that read back as mantissa * 2^exponent, the nearest
 * of them when two qualify: Python's repr (David Gay's dtoa, mode 0). */
static unsigned shortest(uint64_t m, int e2, char *digits, int *point)
{
    static struct bn r, s, low, high, num, den, c, rest, a, b, down, up;
    bool even = !(m & 1), boundary = m == UINT64_C(1) << 52 && e2 > -1074;
    /* The value is r / s. Reading any decimal in [low, high] / s (open when
     * the mantissa is odd, since ties go to even) gives it back. Below a
     * power of two the gap to the next value down is half as wide. */
    bn_set_u64(&r, 4 * m);
    bn_set_u64(&high, 4 * m + 2);
    bn_set_u64(&low, 4 * m - (boundary ? 1 : 2));
    bn_set_u64(&s, 4);
    if (e2 >= 0) {
        shift_left(&r, (unsigned)e2);
        shift_left(&high, (unsigned)e2);
        shift_left(&low, (unsigned)e2);
    } else {
        shift_left(&s, (unsigned)-e2);
    }
    /* 10^(k-1) <= value < 10^k; log10(2) is about 78913 / 2^18. */
    int bits = 64 - __builtin_clzll(m) + e2;
    int k = floor_div((bits - 1) * 78913, 262144) + 1;
    while (at_least_ten(&r, &s, k)) { ++k; }
    while (!at_least_ten(&r, &s, k - 1)) { --k; }
    for (int p = 1;; ++p) {
        int q = k - p;
        num = r;
        den = s;
        a = low;
        b = high;
        if (q >= 0) {
            scale_ten(&den, (unsigned)q);
        } else {
            scale_ten(&num, (unsigned)-q);
            scale_ten(&a, (unsigned)-q);
            scale_ten(&b, (unsigned)-q);
        }
        /* The candidates c and c + 1 times 10^q lie at num - rest and num - rest + den. */
        (void)bn_divmod(&c, &rest, &num, &den);
        (void)bn_sub(&down, &num, &rest);
        (void)bn_add(&up, &down, &den);
        int lo = bn_compare(&down, &a), hi = bn_compare(&up, &b);
        /* Seventeen digits always suffice, so the loop ends there. */
        bool down_ok = even ? lo >= 0 : lo > 0, up_ok = p == 17 || (even ? hi <= 0 : hi < 0);
        if (!down_ok && !up_ok) { continue; }
        bool choose_up = up_ok;
        if (down_ok && up_ok) {
            shift_left(&rest, 1);
            int side = bn_compare(&rest, &den);
            choose_up = side > 0 || (side == 0 && (low_u64(&c) & 1));
        }
        uint64_t value = low_u64(&c) + choose_up;
        char out[20];
        unsigned n = 0;
        for (; value; value /= 10) { out[n++] = (char)('0' + value % 10); }
        *point = k + (n > (unsigned)p);
        unsigned count = 0;
        while (n) { digits[count++] = out[--n]; }
        while (count > 1 && digits[count - 1] == '0') { --count; }
        return count;
    }
}

size_t jf_float(const char *number, size_t bytes, char *out)
{
    static struct decimal d;
    read_decimal(number, bytes, &d);
    char digits[20];
    unsigned count;
    int point;
    size_t n = 0;
    if (d.negative) { out[n++] = '-'; }
    if (d.count && d.count <= 15 && d.point >= -300 && d.point <= 300) {
        /* Fifteen significant digits always survive a round trip through
         * binary64 (DBL_DIG), so these digits are already the shortest. */
        memcpy(digits, d.digits, d.count);
        count = d.count;
        point = d.point;
    } else {
        uint64_t m = 0;
        int e2 = 0, kind = to_binary(&d, &m, &e2);
        if (kind == 2) {
            memcpy(out + n, "Infinity", 8);
            return n + 8;
        }
        if (!kind) {
            memcpy(out + n, "0.0", 3);
            return n + 3;
        }
        count = shortest(m, e2, digits, &point);
    }
    /* Python's float_repr_style 'short': an exponent below 1e-4 and from 1e16. */
    bool exponential = point <= -4 || point > 16;
    int exponent = point - 1;
    if (exponential) { point = 1; }
    int first = point <= 0 ? point - 1 : 0, last = (int)count;
    if (last < point + !exponential) { last = point + !exponential; }
    for (int i = first; i < last; ++i) {
        if (i == point) { out[n++] = '.'; }
        out[n++] = i >= 0 && i < (int)count ? digits[i] : '0';
    }
    if (exponential) {
        out[n++] = 'e';
        out[n++] = exponent < 0 ? '-' : '+';
        unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
        if (e >= 100) { out[n++] = (char)('0' + e / 100); }
        out[n++] = (char)('0' + e / 10 % 10);
        out[n++] = (char)('0' + e % 10);
    }
    return n;
}

/* Reading ------------------------------------------------------------------ */

void jf_init(struct jf_doc *d, struct jf_node *nodes, uint32_t capacity, char *text, size_t text_capacity)
{
    memset(d, 0, sizeof(*d));
    d->nodes = nodes;
    d->capacity = capacity;
    d->text = text;
    d->text_capacity = text_capacity;
}

/* Records an error at byte offset at, counting lines and columns in code
 * points as Python's JSONDecodeError does. */
static bool error_at(struct jf_doc *d, const char *message, size_t at)
{
    const unsigned char *s = (const unsigned char *)d->input;
    size_t chars = 0, line_start = 0;
    unsigned long line = 1;
    for (size_t i = 0; i < at && i < d->bytes; ++i) {
        if ((s[i] & 0xc0) == 0x80) { continue; }
        ++chars;
        if (s[i] == '\n') {
            ++line;
            line_start = chars;
        }
    }
    d->error.message = message;
    d->error.offset = chars;
    d->error.line = line;
    d->error.column = chars - line_start + 1;
    return false;
}

static enum jf_status invalid(struct jf_doc *d, const char *message, size_t at)
{
    (void)error_at(d, message, at);
    return JF_INVALID;
}

/* The offset of the first byte that is not strict UTF-8, or n. */
static size_t utf8_error(const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        unsigned more = c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
        unsigned char low = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
        unsigned char high = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
        if (!more || i + more >= n || s[i + 1] < low || s[i + 1] > high) { return i; }
        for (unsigned k = 2; k <= more; ++k) {
            if ((s[i + k] & 0xc0) != 0x80) { return i; }
        }
        i += more + 1;
    }
    return n;
}

static void put_utf8(char *out, size_t *n, uint32_t c)
{
    if (c < 0x80) {
        out[(*n)++] = (char)c;
    } else if (c < 0x800) {
        out[(*n)++] = (char)(0xc0 | c >> 6);
        out[(*n)++] = (char)(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        out[(*n)++] = (char)(0xe0 | c >> 12);
        out[(*n)++] = (char)(0x80 | (c >> 6 & 0x3f));
        out[(*n)++] = (char)(0x80 | (c & 0x3f));
    } else {
        out[(*n)++] = (char)(0xf0 | c >> 18);
        out[(*n)++] = (char)(0x80 | (c >> 12 & 0x3f));
        out[(*n)++] = (char)(0x80 | (c >> 6 & 0x3f));
        out[(*n)++] = (char)(0x80 | (c & 0x3f));
    }
}

static bool hex4(const unsigned char *s, uint32_t *value)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned char c = s[i];
        unsigned h = digit(c)      ? c - '0'
            : c >= 'a' && c <= 'f' ? c - 'a' + 10
            : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                   : 16;
        if (h == 16) { return false; }
        v = v << 4 | h;
    }
    *value = v;
    return true;
}

/* A string whose opening quote is at begin, decoded into the text arena
 * (lone surrogates as three-byte sequences), as scanstring_unicode reads
 * it. Decoding never makes a string longer. */
static bool read_string(struct jf_doc *d, size_t begin, size_t *end, uint32_t *text, uint32_t *bytes)
{
    const unsigned char *s = (const unsigned char *)d->input;
    size_t n = d->bytes, at = begin + 1, out = d->text_used;
    for (;;) {
        if (at >= n) { return error_at(d, "Unterminated string starting at", begin); }
        unsigned char c = s[at];
        if (c == '"') { break; }
        if (c < 0x20) { return error_at(d, "Invalid control character at", at); }
        if (c != '\\') {
            if (out == d->text_capacity) { return error_at(d, too_large, at); }
            d->text[out++] = (char)c;
            ++at;
            continue;
        }
        if (at + 1 >= n) { return error_at(d, "Unterminated string starting at", begin); }
        unsigned char e = s[at + 1];
        if (e != 'u') {
            static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            unsigned i = 0;
            while (from[i] && from[i] != (char)e) { ++i; }
            if (!from[i]) { return error_at(d, "Invalid \\escape", at); }
            if (out == d->text_capacity) { return error_at(d, too_large, at); }
            d->text[out++] = to[i];
            at += 2;
            continue;
        }
        /* CPython wants a character after the four digits, and joins a
         * high surrogate to a following \u low surrogate. */
        size_t u = at + 1, after = u + 5;
        uint32_t code, low;
        if (after >= n || !hex4(s + u + 1, &code)) { return error_at(d, "Invalid \\uXXXX escape", u); }
        if (code >= 0xd800 && code <= 0xdbff && after + 6 < n && s[after] == '\\' && s[after + 1] == 'u') {
            if (!hex4(s + after + 2, &low)) { return error_at(d, "Invalid \\uXXXX escape", after + 1); }
            if (low >= 0xdc00 && low <= 0xdfff) {
                code = 0x10000 + ((code - 0xd800) << 10 | (low - 0xdc00));
                after += 6;
            }
        }
        size_t need = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (d->text_capacity - out < need) { return error_at(d, too_large, at); }
        put_utf8(d->text, &out, code);
        at = after;
    }
    *text = (uint32_t)d->text_used;
    *bytes = (uint32_t)(out - d->text_used);
    d->text_used = out;
    *end = at + 1;
    return true;
}

/* CPython's _match_number_unicode: a prefix match of the JSON grammar. */
static bool read_number(const unsigned char *s, size_t n, size_t at, size_t *end, bool *fraction)
{
    size_t i = at;
    if (s[i] == '-' && ++i >= n) { return false; }
    if (s[i] >= '1' && s[i] <= '9') {
        while (++i < n && digit(s[i])) {}
    } else if (s[i] == '0') {
        ++i;
    } else {
        return false;
    }
    *fraction = false;
    if (i + 1 < n && s[i] == '.' && digit(s[i + 1])) {
        *fraction = true;
        for (i += 2; i < n && digit(s[i]); ++i) {}
    }
    if (i + 1 < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t e = i++;
        if (i + 1 < n && (s[i] == '-' || s[i] == '+')) { ++i; }
        while (i < n && digit(s[i])) { ++i; }
        if (digit(s[i - 1])) {
            *fraction = true;
        } else {
            i = e;
        }
    }
    *end = i;
    return true;
}

static size_t skip(const unsigned char *s, size_t n, size_t at)
{
    while (at < n && space(s[at])) { ++at; }
    return at;
}

static int compare_keys(const struct jf_doc *d, uint32_t a, uint32_t b)
{
    const struct jf_node *x = &d->nodes[a], *y = &d->nodes[b];
    uint32_t n = x->key_bytes < y->key_bytes ? x->key_bytes : y->key_bytes;
    for (uint32_t i = 0; i < n; ++i) {
        unsigned char p = (unsigned char)d->text[x->key + i], q = (unsigned char)d->text[y->key + i];
        if (p != q) { return p < q ? -1 : 1; }
    }
    return x->key_bytes < y->key_bytes ? -1 : x->key_bytes > y->key_bytes;
}

/* A stable merge sort of a member list, by key (UTF-8 byte order is code
 * point order, as Python sorts str) or by position. */
static uint32_t sort_members(struct jf_doc *d, uint32_t list, bool by_key)
{
    struct jf_node *nodes = d->nodes;
    for (uint32_t width = 1;; width *= 2) {
        uint32_t p = list, tail = JF_NONE, merges = 0;
        list = JF_NONE;
        while (p != JF_NONE) {
            ++merges;
            uint32_t q = p, left = 0, right = width;
            while (left < width && q != JF_NONE) {
                ++left;
                q = nodes[q].next;
            }
            while (left || (right && q != JF_NONE)) {
                uint32_t e;
                bool take_left = left &&
                    (!right || q == JF_NONE ||
                     (by_key ? compare_keys(d, p, q) <= 0 : nodes[p].order <= nodes[q].order));
                if (take_left) {
                    e = p;
                    p = nodes[p].next;
                    --left;
                } else {
                    e = q;
                    q = nodes[q].next;
                    --right;
                }
                if (tail == JF_NONE) {
                    list = e;
                } else {
                    nodes[tail].next = e;
                }
                tail = e;
            }
            p = q;
        }
        if (tail != JF_NONE) { nodes[tail].next = JF_NONE; }
        if (merges <= 1) { return list; }
    }
}

/* A repeated key keeps its first position and takes its last value. */
static void merge_duplicates(struct jf_doc *d, struct jf_node *object)
{
    if (object->first == JF_NONE || d->nodes[object->first].next == JF_NONE) { return; }
    object->first = sort_members(d, object->first, true);
    for (uint32_t i = object->first; i != JF_NONE; i = d->nodes[i].next) {
        uint32_t j;
        while ((j = d->nodes[i].next) != JF_NONE && !compare_keys(d, i, j)) {
            struct jf_node *keep = &d->nodes[i], *later = &d->nodes[j];
            keep->type = later->type;
            keep->text = later->text;
            keep->bytes = later->bytes;
            keep->first = later->first;
            keep->next = later->next;
        }
    }
    object->first = sort_members(d, object->first, false);
}

/* Appends a new value to the open container, if any. */
static uint32_t add_value(struct jf_doc *d, unsigned depth, enum jf_type type)
{
    if (d->count == d->capacity) { return JF_NONE; }
    uint32_t index = d->count++;
    struct jf_node *node = &d->nodes[index];
    memset(node, 0, sizeof(*node));
    node->type = (uint8_t)type;
    node->first = node->next = JF_NONE;
    if (depth) {
        struct jf_node *parent = &d->nodes[d->stack[depth - 1].node];
        uint32_t *tail = &d->stack[depth - 1].tail;
        if (parent->type == JF_OBJECT) {
            node->key = d->stack[depth - 1].key;
            node->key_bytes = d->stack[depth - 1].key_bytes;
            node->order = d->stack[depth - 1].members++;
        }
        if (*tail == JF_NONE) {
            parent->first = index;
        } else {
            d->nodes[*tail].next = index;
        }
        *tail = index;
    }
    return index;
}

enum { VALUE, KEY, AFTER };

enum jf_status jf_parse(struct jf_doc *d, const char *json, size_t bytes)
{
    const unsigned char *s = (const unsigned char *)json;
    d->input = json;
    d->bytes = bytes;
    d->count = 0;
    d->text_used = 0;
    d->error.message = NULL;
    d->error.offset = d->error.line = d->error.column = 0;
    size_t bad = utf8_error(s, bytes);
    if (bad < bytes) { return invalid(d, "Invalid UTF-8", bad); }
    if (bytes >= 3 && s[0] == 0xef && s[1] == 0xbb && s[2] == 0xbf) {
        return invalid(d, "Unexpected UTF-8 BOM (decode using utf-8-sig)", 0);
    }
    unsigned depth = 0, state = VALUE;
    size_t at = skip(s, bytes, 0);
    for (;;) {
        if (state == KEY) {
            if (at >= bytes || s[at] != '"') {
                return invalid(d, "Expecting property name enclosed in double quotes", at);
            }
            uint32_t key, key_bytes;
            if (!read_string(d, at, &at, &key, &key_bytes)) { break; }
            d->stack[depth - 1].key = key;
            d->stack[depth - 1].key_bytes = key_bytes;
            at = skip(s, bytes, at);
            if (at >= bytes || s[at] != ':') { return invalid(d, "Expecting ':' delimiter", at); }
            at = skip(s, bytes, at + 1);
            state = VALUE;
            continue;
        }
        if (state == AFTER) {
            if (!depth) {
                at = skip(s, bytes, at);
                return at == bytes ? JF_OK : invalid(d, "Extra data", at);
            }
            struct jf_node *container = &d->nodes[d->stack[depth - 1].node];
            bool object = container->type == JF_OBJECT;
            at = skip(s, bytes, at);
            if (at < bytes && s[at] == (object ? '}' : ']')) {
                ++at;
                if (object) { merge_duplicates(d, container); }
                --depth;
                continue;
            }
            if (at >= bytes || s[at] != ',') { return invalid(d, "Expecting ',' delimiter", at); }
            at = skip(s, bytes, at + 1);
            state = object ? KEY : VALUE;
            continue;
        }
        /* A value starts at at: CPython's scan_once_unicode. */
        if (at >= bytes) { return invalid(d, "Expecting value", at); }
        unsigned char c = s[at];
        enum jf_type type;
        size_t end = at;
        bool fraction = false;
        if (c == '{' || c == '[') {
            type = c == '{' ? JF_OBJECT : JF_ARRAY;
            if (depth == JF_DEPTH) { return invalid(d, "Nesting too deep", at); }
        } else if (c == '"') {
            type = JF_STRING;
        } else if (c == 'n' && at + 3 < bytes && s[at + 1] == 'u' && s[at + 2] == 'l' && s[at + 3] == 'l') {
            type = JF_NULL;
            end = at + 4;
        } else if (c == 't' && at + 3 < bytes && s[at + 1] == 'r' && s[at + 2] == 'u' && s[at + 3] == 'e') {
            type = JF_TRUE;
            end = at + 4;
        } else if (c == 'f' && at + 4 < bytes && s[at + 1] == 'a' && s[at + 2] == 'l' && s[at + 3] == 's' &&
                   s[at + 4] == 'e') {
            type = JF_FALSE;
            end = at + 5;
        } else if (read_number(s, bytes, at, &end, &fraction)) {
            type = fraction ? JF_FLOAT : JF_INTEGER;
        } else {
            return invalid(d, "Expecting value", at);
        }
        uint32_t index = add_value(d, depth, type);
        if (index == JF_NONE) {
            (void)error_at(d, too_large, at);
            break;
        }
        struct jf_node *node = &d->nodes[index];
        if (type == JF_OBJECT || type == JF_ARRAY) {
            d->stack[depth].node = index;
            d->stack[depth].tail = JF_NONE;
            d->stack[depth].members = 0;
            ++depth;
            at = skip(s, bytes, at + 1);
            if (at < bytes && s[at] == (type == JF_OBJECT ? '}' : ']')) {
                ++at;
                --depth;
                state = AFTER;
            } else {
                state = type == JF_OBJECT ? KEY : VALUE;
            }
            continue;
        }
        if (type == JF_STRING) {
            if (!read_string(d, at, &end, &node->text, &node->bytes)) { break; }
        } else {
            node->text = (uint32_t)at;
            node->bytes = (uint32_t)(end - at);
        }
        at = end;
        state = AFTER;
    }
    return d->error.message == too_large ? JF_FULL : JF_INVALID;
}

/* Writing ------------------------------------------------------------------ */

struct sink {
    jf_write_fn write;
    void *context;
    size_t used;
    bool ok;
    char buffer[512];
};

static void flush(struct sink *o)
{
    if (o->ok && o->used) { o->ok = o->write(o->context, o->buffer, o->used); }
    o->used = 0;
}

static void put(struct sink *o, const char *data, size_t n)
{
    while (n && o->ok) {
        if (o->used == sizeof(o->buffer)) { flush(o); }
        size_t room = sizeof(o->buffer) - o->used, take = n < room ? n : room;
        memcpy(o->buffer + o->used, data, take);
        o->used += take;
        data += take;
        n -= take;
    }
}

static void put_char(struct sink *o, char c) { put(o, &c, 1); }

static void put_escape(struct sink *o, uint32_t code)
{
    static const char hex[] = "0123456789abcdef";
    char e[6] = {'\\', 'u', hex[code >> 12 & 15], hex[code >> 8 & 15], hex[code >> 4 & 15], hex[code & 15]};
    put(o, e, sizeof(e));
}

/* As json.encoder's encode_basestring_ascii, or encode_basestring. Lone
 * surrogates, which Python cannot encode as UTF-8, are always escaped. */
static void put_string(struct sink *o, const char *text, size_t n, bool ascii)
{
    const unsigned char *s = (const unsigned char *)text;
    put_char(o, '"');
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        size_t start = i;
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
            while (i < n && s[i] >= 0x20 && s[i] < 0x7f && s[i] != '"' && s[i] != '\\') { ++i; }
            put(o, text + start, i - start);
            continue;
        }
        static const char from[] = "\"\\\b\f\n\r\t", to[] = "\"\\bfnrt";
        unsigned k = 0;
        while (k < 7 && from[k] != (char)c) { ++k; }
        if (k < 7) {
            put_char(o, '\\');
            put_char(o, to[k]);
            ++i;
            continue;
        }
        if (c < 0x80) {
            if (c < 0x20 || ascii) {
                put_escape(o, c);
            } else {
                put_char(o, (char)c);
            }
            ++i;
            continue;
        }
        unsigned more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
        uint32_t code = c & (0x3fu >> more);
        for (unsigned j = 1; j <= more && i + j < n; ++j) { code = code << 6 | (s[i + j] & 0x3f); }
        i += more + 1;
        bool surrogate = code >= 0xd800 && code <= 0xdfff;
        if (!ascii && !surrogate) {
            put(o, text + start, more + 1);
        } else if (code >= 0x10000) {
            put_escape(o, 0xd800 + ((code - 0x10000) >> 10));
            put_escape(o, 0xdc00 + ((code - 0x10000) & 0x3ff));
        } else {
            put_escape(o, code);
        }
    }
    put_char(o, '"');
}

static void put_scalar(struct sink *o, const struct jf_doc *d, const struct jf_node *node, bool ascii)
{
    const char *number = d->input + node->text;
    char repr[JF_FLOAT_BYTES];
    switch (node->type) {
        case JF_NULL: put(o, "null", 4); break;
        case JF_TRUE: put(o, "true", 4); break;
        case JF_FALSE: put(o, "false", 5); break;
        case JF_STRING: put_string(o, d->text + node->text, node->bytes, ascii); break;
        case JF_INTEGER:
            /* int("-0") is 0. */
            if (node->bytes == 2 && number[0] == '-' && number[1] == '0') {
                put_char(o, '0');
            } else {
                put(o, number, node->bytes);
            }
            break;
        default: put(o, repr, jf_float(number, node->bytes, repr));
    }
}

static void newline(struct sink *o, const struct jf_style *style, unsigned level)
{
    if (style->indent < 0 && !style->tab) { return; }
    put_char(o, '\n');
    unsigned width = style->tab ? 1 : (unsigned)style->indent;
    for (unsigned i = 0; i < level * width; ++i) { put_char(o, style->tab ? '\t' : ' '); }
}

bool jf_write(struct jf_doc *d, const struct jf_style *style, jf_write_fn write, void *context)
{
    static struct sink o;
    o.write = write;
    o.context = context;
    o.used = 0;
    o.ok = true;
    if (!d->count) { return false; }
    bool compact = style->indent < 0 && !style->tab;
    unsigned depth = 0;
    uint32_t current = 0;
    for (;;) {
        struct jf_node *node = &d->nodes[current];
        if (depth && d->nodes[d->stack[depth - 1].node].type == JF_OBJECT) {
            put_string(&o, d->text + node->key, node->key_bytes, style->ascii);
            put(&o, ": ", compact ? 1 : 2);
        }
        bool container = node->type == JF_OBJECT || node->type == JF_ARRAY;
        if (container && node->first != JF_NONE) {
            if (node->type == JF_OBJECT && style->sort_keys) { node->first = sort_members(d, node->first, true); }
            put_char(&o, node->type == JF_OBJECT ? '{' : '[');
            d->stack[depth++].node = current;
            newline(&o, style, depth);
            current = node->first;
            continue;
        }
        if (container) {
            put(&o, node->type == JF_OBJECT ? "{}" : "[]", 2);
        } else {
            put_scalar(&o, d, node, style->ascii);
        }
        /* Close every container this value ends. */
        while (depth && d->nodes[current].next == JF_NONE) {
            current = d->stack[--depth].node;
            newline(&o, style, depth);
            put_char(&o, d->nodes[current].type == JF_OBJECT ? '}' : ']');
        }
        if (!depth) { break; }
        put_char(&o, ',');
        newline(&o, style, depth);
        current = d->nodes[current].next;
    }
    put_char(&o, '\n');
    flush(&o);
    return o.ok;
}
