/* sort keys and uniq fields (task 695); see sortkey.h. begfield, limfield,
 * keycompare and compare follow coreutils 9.0 src/sort.c, numcompare
 * gnulib's strnumcmp-in.h, and find_field and different src/uniq.c. */
#include "sortkey.h"

static bool blank(unsigned char c) { return c == ' ' || c == '\t' || c == '\n'; }
static unsigned char upper(unsigned char c) { return c >= 'a' && c <= 'z' ? (unsigned char)(c - 32) : c; }
static bool digit(int c) { return c >= '0' && c <= '9'; }

void sk_init(struct sk_order *o)
{
    o->count = 0;
    o->tab = -1;
    o->unique = o->stable = false;
    o->global = (struct sk_key){SK_WHOLE, 0, SK_WHOLE, 0, false, false, false, false, false};
}

bool sk_flag(struct sk_order *o, char letter)
{
    switch (letter) {
        case 'b': o->global.skip_start = o->global.skip_end = true; return true;
        case 'f': o->global.fold = true; return true;
        case 'n': o->global.numeric = true; return true;
        case 'r': o->global.reverse = true; return true;
        case 's': o->stable = true; return true;
        case 'u': o->unique = true; return true;
        default: return false;
    }
}

static const char *count_of(const char *s, size_t *value, bool *ok)
{
    size_t v = 0;
    *ok = digit(*s);
    for (; digit(*s); ++s) {
        size_t next = v * 10 + (size_t)(*s - '0');
        v = next / 10 == v ? next : SIZE_MAX - 1; /* saturate, as GNU does */
    }
    *value = v;
    return s;
}

static const char *ordering(const char *s, struct sk_key *key, bool start)
{
    for (;; ++s) {
        if (*s == 'b') {
            *(start ? &key->skip_start : &key->skip_end) = true;
        } else if (*s == 'f') {
            key->fold = true;
        } else if (*s == 'n') {
            key->numeric = true;
        } else if (*s == 'r') {
            key->reverse = true;
        } else {
            return s;
        }
    }
}

const char *sk_key(struct sk_order *o, const char *spec)
{
    if (o->count == SK_KEYS) { return "too many keys"; }
    struct sk_key key = {0, 0, 0, 0, false, false, false, false, false};
    bool ok;
    const char *s = count_of(spec, &key.sword, &ok);
    if (!ok) { return "invalid number at field start"; }
    if (!key.sword--) { return "field number is zero"; }
    if (*s == '.') {
        s = count_of(s + 1, &key.schar, &ok);
        if (!ok) { return "invalid number after '.'"; }
        if (!key.schar--) { return "character offset is zero"; }
    }
    if (!key.sword && !key.schar) { key.sword = SK_WHOLE; }
    s = ordering(s, &key, true);
    if (*s != ',') {
        key.eword = SK_WHOLE;
        key.echar = 0;
    } else {
        s = count_of(s + 1, &key.eword, &ok);
        if (!ok) { return "invalid number after ','"; }
        if (!key.eword--) { return "field number is zero"; }
        if (*s == '.') {
            s = count_of(s + 1, &key.echar, &ok);
            if (!ok) { return "invalid number after '.'"; }
        }
        s = ordering(s, &key, false);
    }
    if (*s) { return "stray character in field spec"; }
    o->keys[o->count++] = key;
    return 0;
}

const char *sk_argument(struct sk_order *o, const char *arg, const char *next, bool *took_next)
{
    *took_next = false;
    if (arg[0] != '-' || !arg[1]) { return "not an option"; }
    for (const char *p = arg + 1; *p; ++p) {
        if (*p == 't' || *p == 'k') {
            const char *value = p[1] ? p + 1 : next;
            *took_next = !p[1];
            if (!value) { return "option requires an argument"; }
            if (*p == 'k') { return sk_key(o, value); }
            if (!value[0]) { return "empty tab"; }
            if (value[1]) { return "multi-character tab"; }
            if (o->tab >= 0 && o->tab != (unsigned char)value[0]) { return "incompatible tabs"; }
            o->tab = (unsigned char)value[0];
            return 0;
        }
        if (!sk_flag(o, *p)) { return "invalid option"; }
    }
    return 0;
}

static bool default_compare(const struct sk_key *k) { return !(k->fold || k->skip_start || k->skip_end || k->numeric); }

void sk_finish(struct sk_order *o)
{
    for (unsigned i = 0; i < o->count; ++i) {
        struct sk_key *k = &o->keys[i];
        if (default_compare(k) && !k->reverse) {
            k->fold = o->global.fold;
            k->skip_start = o->global.skip_start;
            k->skip_end = o->global.skip_end;
            k->numeric = o->global.numeric;
            k->reverse = o->global.reverse;
        }
    }
    if (!o->count && !default_compare(&o->global)) { o->keys[o->count++] = o->global; }
}

/* Key positions ---------------------------------------------------------- */

static size_t begin_field(const struct sk_order *o, const struct sk_key *k, const char *s, size_t n)
{
    size_t p = 0;
    if (k->sword == SK_WHOLE) {
        if (k->skip_start) {
            while (p < n && blank((unsigned char)s[p])) { ++p; }
        }
        return p;
    }
    for (size_t word = k->sword; p < n && word; --word) {
        if (o->tab >= 0) {
            while (p < n && (unsigned char)s[p] != o->tab) { ++p; }
            if (p < n) { ++p; }
        } else {
            while (p < n && blank((unsigned char)s[p])) { ++p; }
            while (p < n && !blank((unsigned char)s[p])) { ++p; }
        }
    }
    if (k->skip_start) {
        while (p < n && blank((unsigned char)s[p])) { ++p; }
    }
    return n - p < k->schar ? n : p + k->schar;
}

static size_t limit_field(const struct sk_order *o, const struct sk_key *k, const char *s, size_t n)
{
    if (k->eword == SK_WHOLE) { return n; }
    size_t p = 0, eword = k->eword + !k->echar;
    while (p < n && eword--) {
        if (o->tab >= 0) {
            while (p < n && (unsigned char)s[p] != o->tab) { ++p; }
            if (p < n && (eword || k->echar)) { ++p; }
        } else {
            while (p < n && blank((unsigned char)s[p])) { ++p; }
            while (p < n && !blank((unsigned char)s[p])) { ++p; }
        }
    }
    if (k->echar) {
        if (k->skip_end) {
            while (p < n && blank((unsigned char)s[p])) { ++p; }
        }
        p = n - p < k->echar ? n : p + k->echar;
    }
    return p;
}

/* Numbers as strings -------------------------------------------------------- */

struct cursor {
    const char *s;
    size_t n, i;
};
static int at(const struct cursor *c) { return c->i < c->n ? (unsigned char)c->s[c->i] : 0; }
static int next(struct cursor *c)
{
    ++c->i;
    return at(c);
}

static int fraction_compare(struct cursor *a, struct cursor *b)
{
    if (at(a) == '.' && at(b) == '.') {
        for (;;) {
            int x = next(a), y = next(b);
            if (x != y) { break; }
            if (!digit(x)) { return 0; }
        }
        if (digit(at(a)) && digit(at(b))) { return at(a) - at(b); }
        if (digit(at(a))) { goto a_trailing; }
        if (digit(at(b))) { goto b_trailing; }
        return 0;
    }
    if (at(a) == '.') {
        ++a->i;
    a_trailing:
        while (at(a) == '0') { ++a->i; }
        return digit(at(a));
    }
    if (at(b) == '.') {
        ++b->i;
    b_trailing:
        while (at(b) == '0') { ++b->i; }
        return -digit(at(b));
    }
    return 0;
}

/* gnulib numcompare with '.' and no thousands separator (the C locale). */
static int number_compare(struct cursor *a, struct cursor *b)
{
    while (blank((unsigned char)at(a))) { ++a->i; }
    while (blank((unsigned char)at(b))) { ++b->i; }
    int x = at(a), y = at(b);
    if (x == '-') {
        do {
            x = next(a);
        } while (x == '0');
        if (y != '-') {
            if (x == '.') {
                do {
                    x = next(a);
                } while (x == '0');
            }
            if (digit(x)) { return -1; }
            while (y == '0') { y = next(b); }
            if (y == '.') {
                do {
                    y = next(b);
                } while (y == '0');
            }
            return -digit(y);
        }
        do {
            y = next(b);
        } while (y == '0');
        while (x == y && digit(x)) {
            x = next(a);
            y = next(b);
        }
        if ((x == '.' && !digit(y)) || (y == '.' && !digit(x))) { return fraction_compare(b, a); }
        int difference = y - x;
        size_t la = 0, lb = 0;
        for (; digit(x); ++la) { x = next(a); }
        for (; digit(y); ++lb) { y = next(b); }
        if (la != lb) { return la < lb ? 1 : -1; }
        return la ? difference : 0;
    }
    if (y == '-') {
        do {
            y = next(b);
        } while (y == '0');
        if (y == '.') {
            do {
                y = next(b);
            } while (y == '0');
        }
        if (digit(y)) { return 1; }
        while (x == '0') { x = next(a); }
        if (x == '.') {
            do {
                x = next(a);
            } while (x == '0');
        }
        return digit(x);
    }
    while (x == '0') { x = next(a); }
    while (y == '0') { y = next(b); }
    while (x == y && digit(x)) {
        x = next(a);
        y = next(b);
    }
    if ((x == '.' && !digit(y)) || (y == '.' && !digit(x))) { return fraction_compare(a, b); }
    int difference = x - y;
    size_t la = 0, lb = 0;
    for (; digit(x); ++la) { x = next(a); }
    for (; digit(y); ++lb) { y = next(b); }
    if (la != lb) { return la < lb ? -1 : 1; }
    return la ? difference : 0;
}

/* Comparison ---------------------------------------------------------------- */

static int key_compare(const struct sk_order *o, const char *a, size_t an, const char *b, size_t bn)
{
    for (unsigned i = 0; i < o->count; ++i) {
        const struct sk_key *k = &o->keys[i];
        size_t la = limit_field(o, k, a, an), lb = limit_field(o, k, b, bn);
        size_t ta = begin_field(o, k, a, an), tb = begin_field(o, k, b, bn);
        /* Field ends before field starts are empty fields. */
        if (la < ta) { la = ta; }
        if (lb < tb) { lb = tb; }
        size_t lena = la - ta, lenb = lb - tb;
        int diff = 0;
        if (k->numeric) {
            struct cursor x = {a + ta, lena, 0}, y = {b + tb, lenb, 0};
            diff = number_compare(&x, &y);
        } else if (!lena) {
            diff = -(lenb != 0);
        } else if (!lenb) {
            diff = 1;
        } else {
            size_t n = lena < lenb ? lena : lenb;
            for (size_t j = 0; j < n && !diff; ++j) {
                unsigned char x = (unsigned char)a[ta + j], y = (unsigned char)b[tb + j];
                diff = k->fold ? upper(x) - upper(y) : x - y;
            }
            if (!diff) { diff = lena < lenb ? -1 : lena != lenb; }
        }
        if (diff) { return k->reverse ? -diff : diff; }
    }
    return 0;
}

int sk_compare(const struct sk_order *o, const char *a, size_t an, const char *b, size_t bn)
{
    if (o->count) {
        int diff = key_compare(o, a, an, b, bn);
        if (diff || o->unique || o->stable) { return diff; }
    }
    /* The last resort: the whole lines as bytes. */
    int diff = 0;
    size_t n = an < bn ? an : bn;
    for (size_t j = 0; j < n && !diff; ++j) { diff = (unsigned char)a[j] - (unsigned char)b[j]; }
    if (!diff) { diff = an < bn ? -1 : an != bn; }
    return o->global.reverse ? -diff : diff;
}

void sk_merge_sort(uint32_t *index, uint32_t *temp, size_t count, sk_less compare, void *context)
{
    /* Bottom-up: runs of width 1, 2, 4 ... merged between the two arrays. */
    uint32_t *from = index, *to = temp;
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t left = 0; left < count; left += 2 * width) {
            size_t middle = left + width < count ? left + width : count;
            size_t right = middle + width < count ? middle + width : count;
            size_t i = left, j = middle, k = left;
            while (i < middle && j < right) {
                to[k++] = compare(context, from[j], from[i]) < 0 ? from[j++] : from[i++];
            }
            while (i < middle) { to[k++] = from[i++]; }
            while (j < right) { to[k++] = from[j++]; }
        }
        uint32_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != index) {
        for (size_t i = 0; i < count; ++i) { index[i] = from[i]; }
    }
}

/* uniq ----------------------------------------------------------------------- */

void uq_init(struct uq_options *u)
{
    u->skip_fields = u->skip_chars = 0;
    u->check_chars = SIZE_MAX;
    u->ignore_case = u->counts = u->repeated = u->single = false;
}

const char *uq_argument(struct uq_options *u, const char *arg, const char *next, bool *took_next)
{
    *took_next = false;
    if (arg[0] != '-' || !arg[1]) { return "not an option"; }
    for (const char *p = arg + 1; *p; ++p) {
        if (*p == 'f' || *p == 's' || *p == 'w') {
            const char *value = p[1] ? p + 1 : next;
            *took_next = !p[1];
            size_t v;
            bool ok;
            if (!value || *count_of(value, &v, &ok) || !ok) { return "invalid number"; }
            *(*p == 'f' ? &u->skip_fields : *p == 's' ? &u->skip_chars : &u->check_chars) = v;
            return 0;
        }
        bool *flag = *p == 'c' ? &u->counts
            : *p == 'd'        ? &u->repeated
            : *p == 'u'        ? &u->single
            : *p == 'i'        ? &u->ignore_case
                               : 0;
        if (!flag) { return "invalid option"; }
        *flag = true;
    }
    return 0;
}

static size_t skipped(const struct uq_options *u, const char *s, size_t n)
{
    size_t i = 0;
    for (size_t field = 0; field < u->skip_fields && i < n; ++field) {
        while (i < n && blank((unsigned char)s[i])) { ++i; }
        while (i < n && !blank((unsigned char)s[i])) { ++i; }
    }
    return i + (u->skip_chars < n - i ? u->skip_chars : n - i);
}

bool uq_same(const struct uq_options *u, const char *a, size_t an, const char *b, size_t bn)
{
    size_t i = skipped(u, a, an), j = skipped(u, b, bn);
    a += i;
    b += j;
    an -= i;
    bn -= j;
    if (an > u->check_chars) { an = u->check_chars; }
    if (bn > u->check_chars) { bn = u->check_chars; }
    if (an != bn) { return false; }
    for (size_t k = 0; k < an; ++k) {
        unsigned char x = (unsigned char)a[k], y = (unsigned char)b[k];
        if (u->ignore_case ? upper(x) != upper(y) : x != y) { return false; }
    }
    return true;
}
