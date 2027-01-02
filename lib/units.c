/* Unit conversion (task 693); see units.h. Each unit is a factor (and, for
 * temperatures, an offset) written as an exact decimal or a fraction:
 * value in the base unit = (value + offset) * factor. A conversion is one
 * exact fraction, rounded once when it is printed. */
#include "units.h"
#include "bigint.h"
#include <stdint.h>

void *memcpy(void *, const void *, size_t);

enum { PREFIX = 1, BINARY = 2 };

struct unit {
    const char *symbols; /* space-separated; the first is the name listed */
    const char *words; /* long names, which take word prefixes (kilometre) */
    uint8_t kind, flags;
    const char *factor, *offset;
};

/* Exact definitions: NIST SP 811 appendix B and NIST Handbook 44 appendix C. */
static const struct unit units[] = {
    {"m", "meter metre", UN_LENGTH, PREFIX, "1", 0},
    {"in", "inch", UN_LENGTH, 0, "0.0254", 0},
    {"ft", "foot feet", UN_LENGTH, 0, "0.3048", 0},
    {"yd", "yard", UN_LENGTH, 0, "0.9144", 0},
    {"mi", "mile", UN_LENGTH, 0, "1609.344", 0},
    {"nmi", "nauticalmile", UN_LENGTH, 0, "1852", 0},
    {"mil", "thou", UN_LENGTH, 0, "0.0000254", 0},
    {"hand", "", UN_LENGTH, 0, "0.1016", 0},
    {"ftm", "fathom", UN_LENGTH, 0, "1.8288", 0},
    {"link", "", UN_LENGTH, 0, "0.201168", 0},
    {"rd", "rod", UN_LENGTH, 0, "5.0292", 0},
    {"ch", "chain", UN_LENGTH, 0, "20.1168", 0},
    {"fur", "furlong", UN_LENGTH, 0, "201.168", 0},
    {"lea", "league", UN_LENGTH, 0, "4828.032", 0},
    {"\xc3\x85", "angstrom", UN_LENGTH, 0, "0.0000000001", 0},
    {"micron", "", UN_LENGTH, 0, "0.000001", 0},
    {"au", "astronomicalunit", UN_LENGTH, 0, "149597870700", 0},
    {"ly", "lightyear", UN_LENGTH, 0, "9460730472580800", 0},
    {"pc", "parsec", UN_LENGTH, 0, "30856775814913673", 0},
    {"g", "gram gramme", UN_MASS, PREFIX, "1", 0},
    {"t", "tonne", UN_MASS, PREFIX, "1000000", 0},
    {"lb lbs", "pound", UN_MASS, 0, "453.59237", 0},
    {"oz", "ounce", UN_MASS, 0, "28.349523125", 0},
    {"st", "stone", UN_MASS, 0, "6350.29318", 0},
    {"gr", "grain", UN_MASS, 0, "0.06479891", 0},
    {"dr", "dram", UN_MASS, 0, "1.7718451953125", 0},
    {"ct", "carat", UN_MASS, 0, "0.2", 0},
    {"ton", "shortton", UN_MASS, 0, "907184.74", 0},
    {"longton", "", UN_MASS, 0, "1016046.9088", 0},
    {"cwt", "hundredweight", UN_MASS, 0, "45359.237", 0},
    {"ozt", "troyounce", UN_MASS, 0, "31.1034768", 0},
    {"lbt", "troypound", UN_MASS, 0, "373.2417216", 0},
    {"dwt", "pennyweight", UN_MASS, 0, "1.55517384", 0},
    {"slug", "", UN_MASS, 0, "44482216152605/3048000000", 0},
    {"s sec", "second", UN_TIME, PREFIX, "1", 0},
    {"min", "minute", UN_TIME, 0, "60", 0},
    {"h hr", "hour", UN_TIME, 0, "3600", 0},
    {"d", "day", UN_TIME, 0, "86400", 0},
    {"wk", "week", UN_TIME, 0, "604800", 0},
    {"fortnight", "", UN_TIME, 0, "1209600", 0},
    {"mo", "month", UN_TIME, 0, "2629800", 0},
    {"yr", "year", UN_TIME, 0, "31557600", 0},
    {"decade", "", UN_TIME, 0, "315576000", 0},
    {"century", "centuries", UN_TIME, 0, "3155760000", 0},
    {"millennium", "millennia", UN_TIME, 0, "31557600000", 0},
    {"L l", "liter litre", UN_VOLUME, PREFIX, "1", 0},
    {"m3 m^3", "cubicmeter cubicmetre", UN_VOLUME, 0, "1000", 0},
    {"dm3 dm^3", "", UN_VOLUME, 0, "1", 0},
    {"cm3 cm^3 cc", "", UN_VOLUME, 0, "0.001", 0},
    {"mm3 mm^3", "", UN_VOLUME, 0, "0.000001", 0},
    {"km3 km^3", "", UN_VOLUME, 0, "1000000000000", 0},
    {"in3 in^3", "cubicinch", UN_VOLUME, 0, "0.016387064", 0},
    {"ft3 ft^3", "cubicfoot cubicfeet", UN_VOLUME, 0, "28.316846592", 0},
    {"yd3 yd^3", "cubicyard", UN_VOLUME, 0, "764.554857984", 0},
    {"gal", "gallon", UN_VOLUME, 0, "3.785411784", 0},
    {"qt", "quart", UN_VOLUME, 0, "0.946352946", 0},
    {"pt", "pint", UN_VOLUME, 0, "0.473176473", 0},
    {"cup", "", UN_VOLUME, 0, "0.2365882365", 0},
    {"floz", "fluidounce", UN_VOLUME, 0, "0.0295735295625", 0},
    {"tbsp", "tablespoon", UN_VOLUME, 0, "0.01478676478125", 0},
    {"tsp", "teaspoon", UN_VOLUME, 0, "0.00492892159375", 0},
    {"impgal", "", UN_VOLUME, 0, "4.54609", 0},
    {"impqt", "", UN_VOLUME, 0, "1.1365225", 0},
    {"imppt", "", UN_VOLUME, 0, "0.56826125", 0},
    {"impfloz", "", UN_VOLUME, 0, "0.0284130625", 0},
    {"bbl", "barrel", UN_VOLUME, 0, "158.987294928", 0},
    {"bu", "bushel", UN_VOLUME, 0, "35.23907016688", 0},
    {"acreft", "acrefoot", UN_VOLUME, 0, "1233481.83754752", 0},
    {"m/s mps", "", UN_SPEED, 0, "1", 0},
    {"km/h kph kmh", "", UN_SPEED, 0, "5/18", 0},
    {"km/s", "", UN_SPEED, 0, "1000", 0},
    {"cm/s", "", UN_SPEED, 0, "0.01", 0},
    {"mph mi/h", "", UN_SPEED, 0, "0.44704", 0},
    {"kn", "knot", UN_SPEED, 0, "463/900", 0},
    {"ft/s fps", "", UN_SPEED, 0, "0.3048", 0},
    {"ft/min fpm", "", UN_SPEED, 0, "0.00508", 0},
    {"in/s ips", "", UN_SPEED, 0, "0.0254", 0},
    {"c", "lightspeed", UN_SPEED, 0, "299792458", 0},
    {"bit b", "bit", UN_DATA, PREFIX | BINARY, "1", 0},
    {"B", "byte octet", UN_DATA, PREFIX | BINARY, "8", 0},
    {"nibble", "", UN_DATA, 0, "4", 0},
    {"K", "kelvin", UN_TEMPERATURE, PREFIX, "1", 0},
    {"C \xc2\xb0"
     "C degC",
     "celsius", UN_TEMPERATURE, 0, "1", "273.15"},
    {"F \xc2\xb0"
     "F degF",
     "fahrenheit", UN_TEMPERATURE, 0, "5/9", "459.67"},
    {"R \xc2\xb0"
     "R degR",
     "rankine", UN_TEMPERATURE, 0, "5/9", 0},
    {"Re", "reaumur", UN_TEMPERATURE, 0, "5/4", "218.52"},
};
enum { UNIT_COUNT = sizeof(units) / sizeof(units[0]) };

struct prefix {
    const char *symbol, *word;
    int power; /* of ten, or of two for binary prefixes */
    bool binary;
};
/* Longer symbols first, so "da" is not read as "d" followed by "a". */
static const struct prefix prefixes[] = {
    {"da", "deca", 1, false},   {"da", "deka", 1, false},    {"Ki", "kibi", 10, true},    {"Mi", "mebi", 20, true},
    {"Gi", "gibi", 30, true},   {"Ti", "tebi", 40, true},    {"Pi", "pebi", 50, true},    {"Ei", "exbi", 60, true},
    {"Zi", "zebi", 70, true},   {"Yi", "yobi", 80, true},    {"Q", "quetta", 30, false},  {"R", "ronna", 27, false},
    {"Y", "yotta", 24, false},  {"Z", "zetta", 21, false},   {"E", "exa", 18, false},     {"P", "peta", 15, false},
    {"T", "tera", 12, false},   {"G", "giga", 9, false},     {"M", "mega", 6, false},     {"k", "kilo", 3, false},
    {"h", "hecto", 2, false},   {"d", "deci", -1, false},    {"c", "centi", -2, false},   {"m", "milli", -3, false},
    {"u", "micro", -6, false},  {"\xc2\xb5", "", -6, false}, {"\xce\xbc", "", -6, false}, {"n", "nano", -9, false},
    {"p", "pico", -12, false},  {"f", "femto", -15, false},  {"a", "atto", -18, false},   {"z", "zepto", -21, false},
    {"y", "yocto", -24, false}, {"r", "ronto", -27, false},  {"q", "quecto", -30, false},
};

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

/* Is name (n bytes) one of the space-separated words of list? */
static bool listed(const char *list, const char *name, size_t n)
{
    for (const char *p = list; *p;) {
        size_t k = 0;
        while (p[k] && p[k] != ' ') { ++k; }
        if (k == n) {
            size_t i = 0;
            while (i < n && p[i] == name[i]) { ++i; }
            if (i == n) { return true; }
        }
        p += k + (p[k] == ' ');
    }
    return false;
}

struct resolved {
    const struct unit *unit;
    int power;
    bool binary;
};

/* A unit, or a prefix and a unit that takes it. */
static bool resolve_exact(const char *name, size_t n, struct resolved *r)
{
    r->power = 0;
    r->binary = false;
    for (unsigned i = 0; i < UNIT_COUNT; ++i) {
        if (listed(units[i].symbols, name, n) || listed(units[i].words, name, n)) {
            r->unit = &units[i];
            return true;
        }
    }
    for (unsigned p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); ++p) {
        for (int word = 0; word < 2; ++word) {
            const char *text = word ? prefixes[p].word : prefixes[p].symbol;
            size_t k = length_of(text);
            if (!k || k >= n) { continue; }
            size_t i = 0;
            while (i < k && text[i] == name[i]) { ++i; }
            if (i < k) { continue; }
            for (unsigned u = 0; u < UNIT_COUNT; ++u) {
                const struct unit *unit = &units[u];
                if (!(unit->flags & PREFIX) || (prefixes[p].binary && !(unit->flags & BINARY))) { continue; }
                if (listed(word ? unit->words : unit->symbols, name + k, n - k)) {
                    r->unit = unit;
                    r->power = prefixes[p].power;
                    r->binary = prefixes[p].binary;
                    return true;
                }
            }
        }
    }
    return false;
}

/* Also as a plural: "miles", "inches", "centuries". */
static bool resolve(const char *name, struct resolved *r)
{
    char singular[48];
    size_t n = length_of(name);
    if (!n || n >= sizeof(singular)) { return false; }
    if (resolve_exact(name, n, r)) { return true; }
    memcpy(singular, name, n + 1);
    if (n > 2 && name[n - 1] == 's' && resolve_exact(name, n - 1, r)) { return true; }
    if (n > 4 && name[n - 2] == 'e' && name[n - 1] == 's' && resolve_exact(name, n - 2, r)) { return true; }
    if (n > 4 && name[n - 3] == 'i' && name[n - 2] == 'e' && name[n - 1] == 's') {
        singular[n - 3] = 'y';
        if (resolve_exact(singular, n - 2, r)) { return true; }
    }
    return false;
}

bool un_kind_of(const char *name, enum un_kind *kind)
{
    struct resolved r;
    if (!resolve(name, &r)) { return false; }
    *kind = (enum un_kind)r.unit->kind;
    return true;
}

const char *un_kind_name(enum un_kind kind)
{
    static const char *const names[] = {"length", "mass", "time", "volume", "speed", "data", "temperature"};
    return kind < UN_KINDS ? names[kind] : "?";
}

/* Exact fractions ---------------------------------------------------------- */

struct fraction {
    struct bn n, d; /* d > 0 */
};

static void set_int(struct bn *b, uint64_t v) { bn_set_u64(b, v); }

static bool times(struct bn *a, const struct bn *b)
{
    static struct bn t;
    if (!bn_mul(&t, a, b)) { return false; }
    *a = t;
    return true;
}

static bool times_power(struct bn *a, unsigned base, unsigned exponent)
{
    static struct bn b, e, p;
    set_int(&b, base);
    set_int(&e, exponent);
    return bn_pow(&p, &b, &e) && times(a, &p);
}

/* A decimal "-12.5e-3", or two of them as "A/B". Exponents are limited so
 * that every product stays within the big integers' 5120 bits. */
static bool parse_decimal(const char *s, size_t n, struct fraction *f)
{
    size_t i = 0;
    bool negative = false, any = false, dot = false;
    if (i < n && (s[i] == '-' || s[i] == '+')) { negative = s[i++] == '-'; }
    set_int(&f->n, 0);
    set_int(&f->d, 1);
    long scale = 0;
    unsigned digits = 0;
    static struct bn ten, digit;
    set_int(&ten, 10);
    for (; i < n && ((s[i] >= '0' && s[i] <= '9') || (s[i] == '.' && !dot)); ++i) {
        if (s[i] == '.') {
            dot = true;
            continue;
        }
        any = true;
        if (f->n.used || s[i] != '0') { ++digits; }
        if (digits > 200) { return false; }
        set_int(&digit, (unsigned)(s[i] - '0'));
        if (!times(&f->n, &ten) || !bn_add(&f->n, &f->n, &digit)) { return false; }
        scale -= dot;
    }
    if (!any) { return false; }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        bool minus = ++i < n && s[i] == '-';
        i += i < n && (s[i] == '-' || s[i] == '+');
        long e = 0;
        bool exponent_digits = false;
        for (; i < n && s[i] >= '0' && s[i] <= '9'; ++i) {
            exponent_digits = true;
            if (e < 100000) { e = e * 10 + (s[i] - '0'); }
        }
        if (!exponent_digits) { return false; }
        scale += minus ? -e : e;
    }
    if (i != n || scale > 400 || scale < -400) { return false; }
    if (!(scale >= 0 ? times_power(&f->n, 10, (unsigned)scale) : times_power(&f->d, 10, (unsigned)-scale))) {
        return false;
    }
    f->n.negative = negative && f->n.used;
    return true;
}

static bool parse_number(const char *s, struct fraction *f)
{
    size_t n = length_of(s), slash = 0;
    while (slash < n && s[slash] != '/') { ++slash; }
    if (slash == n) { return parse_decimal(s, n, f); }
    static struct fraction below;
    if (!parse_decimal(s, slash, f) || !parse_decimal(s + slash + 1, n - slash - 1, &below) || !below.n.used) {
        return false;
    }
    /* (a / b) / (c / d) = (a * d) / (b * c), with the sign kept on top. */
    bool negative = f->n.negative != below.n.negative;
    below.n.negative = false;
    f->n.negative = false;
    if (!times(&f->n, &below.d) || !times(&f->d, &below.n)) { return false; }
    f->n.negative = negative && f->n.used;
    return true;
}

/* f = f + g */
static bool add(struct fraction *f, const struct fraction *g)
{
    static struct bn a, b;
    if (!bn_mul(&a, &f->n, &g->d) || !bn_mul(&b, &g->n, &f->d) || !bn_add(&f->n, &a, &b)) { return false; }
    return times(&f->d, &g->d);
}

/* f = f * g, or f / g */
static bool scale(struct fraction *f, const struct fraction *g, bool divide)
{
    if (!divide) { return times(&f->n, &g->n) && times(&f->d, &g->d); }
    if (!times(&f->n, &g->d) || !times(&f->d, &g->n)) { return false; }
    if (f->d.negative) {
        f->d.negative = false;
        f->n.negative = !f->n.negative && f->n.used;
    }
    return true;
}

static bool apply_prefix(struct fraction *f, const struct resolved *r, bool divide)
{
    if (!r->power) { return true; }
    unsigned base = r->binary ? 2 : 10, e = (unsigned)(r->power < 0 ? -r->power : r->power);
    return times_power((r->power > 0) != divide ? &f->n : &f->d, base, e);
}

/* Writes |f| with digits significant digits as %.*g does, half to even. */
static size_t format(const struct fraction *f, unsigned digits, char *out)
{
    static struct bn a, b, q, r;
    size_t n = 0;
    if (!f->n.used) {
        out[n++] = '0';
        out[n] = 0;
        return n;
    }
    if (f->n.negative) { out[n++] = '-'; }
    /* 10^(k-1) <= |f| < 10^k */
    unsigned nbits = 32 * (f->n.used - 1) + 32 - (unsigned)__builtin_clz(f->n.limb[f->n.used - 1]);
    unsigned dbits = 32 * (f->d.used - 1) + 32 - (unsigned)__builtin_clz(f->d.limb[f->d.used - 1]);
    int log2 = (int)nbits - (int)dbits, k = log2 >= 0 ? log2 * 3 / 10 : -((-log2 * 3 + 9) / 10);
    for (int pass = 0; pass < 2; ++pass) {
        for (;;) {
            a = f->n;
            a.negative = false;
            b = f->d;
            int e = pass ? k - 1 : k; /* pass 0: is |f| >= 10^k? pass 1: is |f| < 10^(k-1)? */
            (void)(e >= 0 ? times_power(&b, 10, (unsigned)e) : times_power(&a, 10, (unsigned)-e));
            int c = bn_compare(&a, &b);
            if (!pass && c >= 0) {
                ++k;
            } else if (pass && c < 0) {
                --k;
            } else {
                break;
            }
        }
    }
    /* c = round(|f| * 10^(digits - k)) */
    a = f->n;
    a.negative = false;
    b = f->d;
    int shift = (int)digits - k;
    (void)(shift >= 0 ? times_power(&a, 10, (unsigned)shift) : times_power(&b, 10, (unsigned)-shift));
    (void)bn_divmod(&q, &r, &a, &b);
    static struct bn twice, one;
    (void)bn_add(&twice, &r, &r);
    int side = bn_compare(&twice, &b);
    if (side > 0 || (side == 0 && q.used && (q.limb[0] & 1))) {
        set_int(&one, 1);
        (void)bn_add(&q, &q, &one);
    }
    char text[UN_DIGITS_MAX + 8]; /* bn_format wants room for a sign and a NUL */
    size_t count = bn_format(&q, 10, text, sizeof(text));
    if (count > digits) {
        /* Rounding carried into a new digit: 9.99 became 10.0. */
        ++k;
        count = digits;
    }
    while (count > 1 && text[count - 1] == '0') { --count; }
    int exponent = k - 1;
    if (exponent < -4 || exponent >= (int)digits) {
        out[n++] = text[0];
        if (count > 1) {
            out[n++] = '.';
            for (size_t i = 1; i < count; ++i) { out[n++] = text[i]; }
        }
        out[n++] = 'e';
        out[n++] = exponent < 0 ? '-' : '+';
        unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
        char reversed[8];
        unsigned m = 0;
        do {
            reversed[m++] = (char)('0' + e % 10);
            e /= 10;
        } while (e);
        if (m < 2) { reversed[m++] = '0'; }
        while (m) { out[n++] = reversed[--m]; }
    } else if (exponent < 0) {
        out[n++] = '0';
        out[n++] = '.';
        for (int i = -1; i > exponent; --i) { out[n++] = '0'; }
        for (size_t i = 0; i < count; ++i) { out[n++] = text[i]; }
    } else {
        for (int i = 0; i <= exponent; ++i) { out[n++] = (size_t)i < count ? text[i] : '0'; }
        if ((size_t)exponent + 1 < count) {
            out[n++] = '.';
            for (size_t i = (size_t)exponent + 1; i < count; ++i) { out[n++] = text[i]; }
        }
    }
    out[n] = 0;
    return n;
}

enum un_status un_convert(const char *value, const char *from, const char *to, unsigned digits, char *out)
{
    static struct fraction x, factor, offset;
    struct resolved source, target;
    out[0] = 0;
    if (!digits || digits > UN_DIGITS_MAX || !parse_number(value, &x)) { return UN_BAD_NUMBER; }
    if (!resolve(from, &source)) { return UN_UNKNOWN_FROM; }
    if (!resolve(to, &target)) { return UN_UNKNOWN_TO; }
    if (source.unit->kind != target.unit->kind) { return UN_MISMATCH; }
    /* base = (x + offset) * factor * prefix; result = base / (factor' * prefix') - offset' */
    bool ok = true;
    if (source.unit->offset) { ok = parse_number(source.unit->offset, &offset) && add(&x, &offset); }
    ok = ok && parse_number(source.unit->factor, &factor) && scale(&x, &factor, false) &&
        apply_prefix(&x, &source, false);
    ok =
        ok && parse_number(target.unit->factor, &factor) && scale(&x, &factor, true) && apply_prefix(&x, &target, true);
    if (ok && target.unit->offset) {
        ok = parse_number(target.unit->offset, &offset);
        offset.n.negative = offset.n.used != 0;
        ok = ok && add(&x, &offset);
    }
    if (!ok) { return UN_BAD_NUMBER; }
    format(&x, digits, out);
    return UN_OK;
}

static bool put(un_write write, void *context, const char *s) { return write(context, s, length_of(s)); }

bool un_list(enum un_kind kind, un_write write, void *context)
{
    static const char *const base[] = {"m", "g", "s", "L", "m/s", "bit", "K"};
    for (unsigned i = 0; i < UNIT_COUNT; ++i) {
        const struct unit *u = &units[i];
        if (u->kind != kind) { continue; }
        bool ok = put(write, context, u->symbols);
        if (u->words[0]) { ok = ok && put(write, context, " ") && put(write, context, u->words); }
        if (u->flags) {
            ok = ok && put(write, context, u->flags & BINARY ? " (SI and IEC prefixes)" : " (SI prefixes)");
        }
        if (u->offset) {
            ok = ok && put(write, context, ": K = (x + ") && put(write, context, u->offset) &&
                put(write, context, ") * ") && put(write, context, u->factor);
        } else {
            ok = ok && put(write, context, " = ") && put(write, context, u->factor) && put(write, context, " ") &&
                put(write, context, base[kind]);
        }
        if (!ok || !put(write, context, "\n")) { return false; }
    }
    return true;
}
