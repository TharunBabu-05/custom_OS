/* X.509 fields in OpenSSL 3's "x509 -text" layout (task 681). Names use
 * OpenSSL 3's default name options (utf8, sep_comma_plus_space): short
 * attribute names, ", " between RDNs, " + " inside one, and strings
 * converted to UTF-8. Each certificate is parsed fully before anything is
 * printed, so a malformed one writes nothing. */
#include "x509_info.h"
#include "sha256.h"

struct der {
    const uint8_t *p;
    size_t n;
};

struct out {
    x509_info_write write;
    void *context;
    bool ok;
    size_t used;
    char buffer[512];
};

/* DER: single-byte tags and definite lengths of at most three bytes, in
 * their shortest form. */
static bool take_any(struct der *in, unsigned *tag, struct der *out)
{
    if (in->n < 2 || (in->p[0] & 0x1f) == 0x1f) { return false; }
    size_t at = 2, n = in->p[1];
    if (n & 0x80) {
        unsigned count = (unsigned)n & 0x7f;
        if (!count || count > 3 || in->n < 2 + count || !in->p[2]) { return false; }
        n = 0;
        for (unsigned i = 0; i < count; ++i) { n = n << 8 | in->p[at++]; }
        if (n < 128) { return false; }
    }
    if (n > in->n - at) { return false; }
    *tag = in->p[0];
    *out = (struct der){in->p + at, n};
    in->p += at + n;
    in->n -= at + n;
    return true;
}

static bool take(struct der *in, unsigned tag, struct der *out)
{
    struct der rest = *in;
    unsigned got;
    if (!take_any(&rest, &got, out) || got != tag) { return false; }
    *in = rest;
    return true;
}

static bool peek(struct der in, unsigned tag) { return in.n && in.p[0] == tag; }

static bool same(struct der a, const char *b, size_t n)
{
    if (a.n != n) { return false; }
    for (size_t i = 0; i < n; ++i) {
        if (a.p[i] != (uint8_t)b[i]) { return false; }
    }
    return true;
}

static void flush(struct out *o)
{
    if (o->ok && o->used && o->write && !o->write(o->context, o->buffer, o->used)) { o->ok = false; }
    o->used = 0;
}

static void put(struct out *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (o->used == sizeof(o->buffer)) { flush(o); }
        o->buffer[o->used++] = s[i];
    }
}

static void text(struct out *o, const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    put(o, s, n);
}

static void decimal(struct out *o, uint64_t v)
{
    char digits[20];
    size_t at = sizeof(digits);
    do {
        digits[--at] = (char)('0' + v % 10);
    } while (v /= 10);
    put(o, digits + at, sizeof(digits) - at);
}

static void hex(struct out *o, uint64_t v, bool upper, unsigned width)
{
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char digits[16];
    size_t at = sizeof(digits);
    do {
        digits[--at] = set[v & 15];
    } while ((v >>= 4) || sizeof(digits) - at < width);
    put(o, digits + at, sizeof(digits) - at);
}

struct oid_name {
    const char *der;
    uint8_t bytes;
    const char *name;
};
#define OID(der, name) {der, sizeof(der) - 1, name}
/* OpenSSL's short names for name attributes. */
static const struct oid_name ATTRIBUTES[] = {
    OID("\x55\x04\x03", "CN"),
    OID("\x55\x04\x04", "SN"),
    OID("\x55\x04\x05", "serialNumber"),
    OID("\x55\x04\x06", "C"),
    OID("\x55\x04\x07", "L"),
    OID("\x55\x04\x08", "ST"),
    OID("\x55\x04\x09", "street"),
    OID("\x55\x04\x0a", "O"),
    OID("\x55\x04\x0b", "OU"),
    OID("\x55\x04\x0c", "title"),
    OID("\x55\x04\x0d", "description"),
    OID("\x55\x04\x0f", "businessCategory"),
    OID("\x55\x04\x11", "postalCode"),
    OID("\x55\x04\x12", "postOfficeBox"),
    OID("\x55\x04\x14", "telephoneNumber"),
    OID("\x55\x04\x29", "name"),
    OID("\x55\x04\x2a", "GN"),
    OID("\x55\x04\x2b", "initials"),
    OID("\x55\x04\x2c", "generationQualifier"),
    OID("\x55\x04\x2d", "x500UniqueIdentifier"),
    OID("\x55\x04\x2e", "dnQualifier"),
    OID("\x55\x04\x41", "pseudonym"),
    OID("\x55\x04\x48", "role"),
    OID("\x55\x04\x61", "organizationIdentifier"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x09\x01", "emailAddress"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x09\x02", "unstructuredName"),
    OID("\x09\x92\x26\x89\x93\xf2\x2c\x64\x01\x19", "DC"),
    OID("\x09\x92\x26\x89\x93\xf2\x2c\x64\x01\x01", "UID"),
    OID("\x2b\x06\x01\x04\x01\x82\x37\x3c\x02\x01\x01", "jurisdictionL"),
    OID("\x2b\x06\x01\x04\x01\x82\x37\x3c\x02\x01\x02", "jurisdictionST"),
    OID("\x2b\x06\x01\x04\x01\x82\x37\x3c\x02\x01\x03", "jurisdictionC"),
};
/* OpenSSL's long names for signature and key algorithms. */
static const struct oid_name ALGORITHMS[] = {
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01", "rsaEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x04", "md5WithRSAEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x05", "sha1WithRSAEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0a", "rsassaPss"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0b", "sha256WithRSAEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0c", "sha384WithRSAEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0d", "sha512WithRSAEncryption"),
    OID("\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0e", "sha224WithRSAEncryption"),
    OID("\x2a\x86\x48\xce\x3d\x02\x01", "id-ecPublicKey"),
    OID("\x2a\x86\x48\xce\x3d\x04\x01", "ecdsa-with-SHA1"),
    OID("\x2a\x86\x48\xce\x3d\x04\x03\x01", "ecdsa-with-SHA224"),
    OID("\x2a\x86\x48\xce\x3d\x04\x03\x02", "ecdsa-with-SHA256"),
    OID("\x2a\x86\x48\xce\x3d\x04\x03\x03", "ecdsa-with-SHA384"),
    OID("\x2a\x86\x48\xce\x3d\x04\x03\x04", "ecdsa-with-SHA512"),
    OID("\x2b\x65\x70", "ED25519"),
    OID("\x2b\x65\x71", "ED448"),
};
/* Named curves: OpenSSL's name, degree and NIST name. */
static const struct curve {
    const char *der;
    uint8_t bytes;
    unsigned bits;
    const char *name, *nist;
} CURVES[] = {
    {"\x2a\x86\x48\xce\x3d\x03\x01\x07", 8, 256, "prime256v1", "P-256"},
    {"\x2b\x81\x04\x00\x22", 5, 384, "secp384r1", "P-384"},
    {"\x2b\x81\x04\x00\x23", 5, 521, "secp521r1", "P-521"},
    {"\x2b\x81\x04\x00\x0a", 5, 256, "secp256k1", NULL},
};
/* otherName types OpenSSL names, all with UTF8String values but SRVName. */
static const struct oid_name OTHER_NAMES[] = {
    OID("\x2b\x06\x01\x04\x01\x82\x37\x14\x02\x03", "UPN"), OID("\x2b\x06\x01\x05\x05\x07\x08\x09", "SmtpUTF8Mailbox"),
    OID("\x2b\x06\x01\x05\x05\x07\x08\x05", "XmppAddr"),    OID("\x2b\x06\x01\x05\x05\x07\x08\x07", "SRVName"),
    OID("\x2b\x06\x01\x05\x05\x07\x08\x08", "NAIRealm"),
};

static const char *lookup(struct der oid, const struct oid_name *table, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (same(oid, table[i].der, table[i].bytes)) { return table[i].name; }
    }
    return NULL;
}

static bool valid_oid(struct der oid)
{
    if (!oid.n || oid.n > 64 || oid.p[oid.n - 1] & 0x80) { return false; }
    bool start = true;
    unsigned length = 0;
    for (size_t i = 0; i < oid.n; ++i) {
        /* A sub-identifier has no leading 0x80 and fits in 63 bits. */
        if ((start && oid.p[i] == 0x80) || ++length > 9) { return false; }
        start = !(oid.p[i] & 0x80);
        if (start) { length = 0; }
    }
    return true;
}

static void dotted(struct out *o, struct der oid)
{
    uint64_t value = 0;
    bool first = true;
    for (size_t i = 0; i < oid.n; ++i) {
        value = value << 7 | (oid.p[i] & 0x7f);
        if (oid.p[i] & 0x80) { continue; }
        if (first) {
            uint64_t arc = value < 40 ? 0 : value < 80 ? 1 : 2;
            decimal(o, arc);
            text(o, ".");
            decimal(o, value - 40 * arc);
            first = false;
        } else {
            text(o, ".");
            decimal(o, value);
        }
        value = 0;
    }
}

static bool named(struct out *o, struct der oid, const struct oid_name *table, size_t count)
{
    if (!valid_oid(oid)) { return false; }
    const char *name = lookup(oid, table, count);
    if (name) {
        text(o, name);
    } else {
        dotted(o, oid);
    }
    return true;
}

/* A code point as UTF-8; C0 controls and DEL as \HH. */
static bool code_point(struct out *o, uint32_t c)
{
    char b[4];
    if (c < 0x20 || c == 0x7f) {
        text(o, "\\");
        hex(o, c, true, 2);
        return true;
    }
    if (c < 0x80) {
        b[0] = (char)c;
        put(o, b, 1);
    } else if (c < 0x800) {
        b[0] = (char)(0xc0 | c >> 6), b[1] = (char)(0x80 | (c & 63));
        put(o, b, 2);
    } else if (c < 0x10000) {
        b[0] = (char)(0xe0 | c >> 12), b[1] = (char)(0x80 | (c >> 6 & 63)), b[2] = (char)(0x80 | (c & 63));
        put(o, b, 3);
    } else if (c < 0x110000) {
        b[0] = (char)(0xf0 | c >> 18), b[1] = (char)(0x80 | (c >> 12 & 63));
        b[2] = (char)(0x80 | (c >> 6 & 63)), b[3] = (char)(0x80 | (c & 63));
        put(o, b, 4);
    } else {
        return false;
    }
    return true;
}

/* A string value converted to UTF-8 the way ASN1_STRFLGS_UTF8_CONVERT does:
 * UTF8String decoded, BMPString 2 and UniversalString 4 bytes a character,
 * and every other type one Latin-1 byte a character. */
static bool string(struct out *o, unsigned tag, struct der value)
{
    if (tag & 0x20) { return false; }
    if (tag == 0x1e || tag == 0x1c) {
        size_t width = tag == 0x1e ? 2 : 4;
        if (value.n % width) { return false; }
        for (size_t i = 0; i < value.n; i += width) {
            uint32_t c = 0;
            for (size_t k = 0; k < width; ++k) { c = c << 8 | value.p[i + k]; }
            if (!code_point(o, c)) { return false; }
        }
        return true;
    }
    for (size_t i = 0; i < value.n;) {
        uint32_t c = value.p[i++];
        if (tag == 0x0c && c >= 0x80) {
            unsigned more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
            static const uint32_t least[] = {0, 0x80, 0x800, 0x10000};
            if (!more || c >= 0xf8 || value.n - i < more) { return false; }
            c &= 0x3f >> more;
            for (unsigned k = 0; k < more; ++k) {
                if ((value.p[i] & 0xc0) != 0x80) { return false; }
                c = c << 6 | (value.p[i++] & 0x3f);
            }
            if (c < least[more]) { return false; }
        }
        if (!code_point(o, c)) { return false; }
    }
    return true;
}

/* A Name as "C=US, O=Example + OU=Unit, CN=host". */
static bool name(struct out *o, struct der name)
{
    bool first = true;
    while (name.n) {
        struct der rdn;
        if (!take(&name, 0x31, &rdn) || !rdn.n) { return false; }
        for (bool inner = false; rdn.n; inner = true) {
            struct der atv, type, value;
            unsigned tag;
            if (!take(&rdn, 0x30, &atv) || !take(&atv, 0x06, &type) || !take_any(&atv, &tag, &value) || atv.n) {
                return false;
            }
            text(o, first ? "" : inner ? " + " : ", ");
            first = false;
            if (!named(o, type, ATTRIBUTES, sizeof(ATTRIBUTES) / sizeof(ATTRIBUTES[0]))) { return false; }
            text(o, "=");
            if (!string(o, tag, value)) { return false; }
        }
    }
    return true;
}

/* X509_NAME_oneline's form, used for DirName: "/C=NZ/CN=a+OU=b", with
 * '/' and '+' escaped and bytes outside ' '..'~' as \xHH. */
static bool oneline(struct out *o, struct der name)
{
    while (name.n) {
        struct der rdn;
        if (!take(&name, 0x31, &rdn) || !rdn.n) { return false; }
        for (bool inner = false; rdn.n; inner = true) {
            struct der atv, type, value;
            unsigned tag;
            if (!take(&rdn, 0x30, &atv) || !take(&atv, 0x06, &type) || !take_any(&atv, &tag, &value) || atv.n ||
                tag & 0x20) {
                return false;
            }
            text(o, inner ? "+" : "/");
            if (!named(o, type, ATTRIBUTES, sizeof(ATTRIBUTES) / sizeof(ATTRIBUTES[0]))) { return false; }
            text(o, "=");
            /* A GeneralString of four-byte units whose first three bytes
             * are all zero prints only each unit's last byte. */
            bool low_only = false;
            if (tag == 0x1b && !(value.n % 4)) {
                low_only = true;
                for (size_t i = 0; i < value.n; ++i) { low_only &= (i & 3) == 3 || !value.p[i]; }
            }
            for (size_t i = 0; i < value.n; ++i) {
                uint8_t c = value.p[i];
                if (low_only && (i & 3) != 3) { continue; }
                if (c < ' ' || c > '~') {
                    text(o, "\\x");
                    hex(o, c, true, 2);
                } else {
                    if (c == '/' || c == '+') { text(o, "\\"); }
                    put(o, (const char *)&c, 1);
                }
            }
        }
    }
    return true;
}

static void two(struct out *o, unsigned v)
{
    char b[2] = {(char)('0' + v / 10), (char)('0' + v % 10)};
    put(o, b, 2);
}

static bool digits(const uint8_t *p, unsigned n, unsigned *value)
{
    *value = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') { return false; }
        *value = *value * 10 + (unsigned)(p[i] - '0');
    }
    return true;
}

/* UTCTime YYMMDDHHMMSSZ or GeneralizedTime YYYYMMDDHHMMSSZ, as ASN1_TIME_print. */
static bool time_value(struct out *o, struct der *in)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    struct der value;
    unsigned year, month, day, hour, minute, second;
    if (take(in, 0x17, &value)) {
        if (value.n != 13 || !digits(value.p, 2, &year)) { return false; }
        year += year < 50 ? 2000 : 1900;
    } else if (!take(in, 0x18, &value) || value.n != 15 || !digits(value.p, 4, &year)) {
        return false;
    }
    const uint8_t *p = value.p + value.n - 11;
    if (!digits(p, 2, &month) || !digits(p + 2, 2, &day) || !digits(p + 4, 2, &hour) || !digits(p + 6, 2, &minute) ||
        !digits(p + 8, 2, &second) || p[10] != 'Z' || month < 1 || month > 12 || !day || hour > 23 || minute > 59 ||
        second > 59) {
        return false;
    }
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    static const uint8_t lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (day > lengths[month - 1] + (unsigned)(month == 2 && leap)) { return false; }
    put(o, months + 3 * (month - 1), 3);
    text(o, day < 10 ? "  " : " ");
    decimal(o, day);
    text(o, " ");
    two(o, hour);
    text(o, ":");
    two(o, minute);
    text(o, ":");
    two(o, second);
    text(o, " ");
    decimal(o, year);
    text(o, " GMT\n");
    return true;
}

/* A DER INTEGER's sign and magnitude (leading zero or sign bytes removed). */
static bool integer(struct der value, bool *negative, struct der *magnitude)
{
    if (!value.n ||
        (value.n > 1 && ((value.p[0] == 0 && !(value.p[1] & 0x80)) || (value.p[0] == 0xff && (value.p[1] & 0x80))))) {
        return false;
    }
    *negative = value.p[0] & 0x80;
    *magnitude = value;
    if (!*negative && value.p[0] == 0 && value.n > 1) { ++magnitude->p, --magnitude->n; }
    return true;
}

static uint64_t unsigned_value(struct der magnitude)
{
    uint64_t v = 0;
    for (size_t i = 0; i < magnitude.n; ++i) { v = v << 8 | magnitude.p[i]; }
    return v;
}

static bool serial(struct out *o, struct der value)
{
    bool negative;
    struct der m;
    if (!integer(value, &negative, &m)) { return false; }
    text(o, "        Serial Number:");
    uint64_t v = 0;
    if (negative) {
        /* The two's complement magnitude, as OpenSSL stores it. */
        static uint8_t bytes[64];
        if (m.n > sizeof(bytes)) { return false; }
        unsigned carry = 1;
        for (size_t i = m.n; i--;) {
            unsigned b = (uint8_t)~m.p[i] + carry;
            bytes[i] = (uint8_t)b;
            carry = b >> 8;
        }
        m.p = bytes;
        while (m.n > 1 && !m.p[0]) { ++m.p, --m.n; }
    }
    v = unsigned_value(m);
    /* OpenSSL prints a serial that fits a 64-bit long, other than -1, in
     * decimal and hex (a 32-bit long takes only 4 bytes this way). */
    bool fits = m.n <= 8 && (negative ? v <= (uint64_t)1 << 63 && v != 1 : v < (uint64_t)1 << 63);
    if (fits) {
        text(o, negative ? " -" : " ");
        decimal(o, v);
        text(o, negative ? " (-0x" : " (0x");
        hex(o, v, false, 1);
        text(o, ")\n");
        return true;
    }
    text(o, negative ? "\n             (Negative)" : "\n            ");
    for (size_t i = 0; i < m.n; ++i) {
        hex(o, m.p[i], false, 2);
        text(o, i + 1 == m.n ? "\n" : ":");
    }
    return true;
}

static bool algorithm(struct out *o, struct der in, const char *label)
{
    struct der sequence, oid;
    if (!take(&in, 0x30, &sequence) || in.n || !take(&sequence, 0x06, &oid)) { return false; }
    text(o, label);
    if (!named(o, oid, ALGORITHMS, sizeof(ALGORITHMS) / sizeof(ALGORITHMS[0]))) { return false; }
    text(o, "\n");
    return true;
}

static size_t bit_length(struct der m)
{
    while (m.n && !m.p[0]) { ++m.p, --m.n; }
    if (!m.n) { return 0; }
    size_t bits = 8 * (m.n - 1);
    for (unsigned top = m.p[0]; top; top >>= 1) { ++bits; }
    return bits;
}

static bool differ(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a, ++b; }
    return *a != *b;
}

static bool public_key(struct out *o, struct der spki)
{
    struct der algorithm_id, oid, key;
    if (!take(&spki, 0x30, &algorithm_id) || !take(&spki, 0x03, &key) || spki.n || !key.n || key.p[0] ||
        !take(&algorithm_id, 0x06, &oid)) {
        return false;
    }
    ++key.p, --key.n;
    text(o, "        Subject Public Key Info:\n            Public Key Algorithm: ");
    if (!named(o, oid, ALGORITHMS, sizeof(ALGORITHMS) / sizeof(ALGORITHMS[0]))) { return false; }
    text(o, "\n");
    const char *kind = lookup(oid, ALGORITHMS, sizeof(ALGORITHMS) / sizeof(ALGORITHMS[0]));
    if (!kind) { return true; }
    if (!differ(kind, "rsaEncryption")) {
        struct der rsa, modulus, exponent, m, e;
        bool negative_m, negative_e;
        if (!take(&key, 0x30, &rsa) || key.n || !take(&rsa, 0x02, &modulus) || !take(&rsa, 0x02, &exponent) || rsa.n ||
            !integer(modulus, &negative_m, &m) || !integer(exponent, &negative_e, &e) || negative_m || negative_e) {
            return false;
        }
        text(o, "                Public-Key: (");
        decimal(o, bit_length(m));
        text(o, " bit)\n");
        if (e.n <= 8) {
            uint64_t v = unsigned_value(e);
            text(o, "                Exponent: ");
            decimal(o, v);
            text(o, " (0x");
            hex(o, v, false, 1);
            text(o, ")\n");
        }
    } else if (!differ(kind, "id-ecPublicKey")) {
        struct der curve_oid;
        if (!take(&algorithm_id, 0x06, &curve_oid) || algorithm_id.n || !key.n) { return false; }
        for (size_t i = 0; i < sizeof(CURVES) / sizeof(CURVES[0]); ++i) {
            if (!same(curve_oid, CURVES[i].der, CURVES[i].bytes)) { continue; }
            text(o, "                Public-Key: (");
            decimal(o, CURVES[i].bits);
            text(o, " bit)\n                ASN1 OID: ");
            text(o, CURVES[i].name);
            text(o, "\n");
            if (CURVES[i].nist) {
                text(o, "                NIST CURVE: ");
                text(o, CURVES[i].nist);
                text(o, "\n");
            }
        }
    } else if (!differ(kind, "ED25519") || !differ(kind, "ED448")) {
        if (algorithm_id.n || key.n != (kind[2] == '2' ? 32u : 57u)) { return false; }
        text(o, "                ");
        text(o, kind);
        text(o, " Public-Key:\n");
    }
    return true;
}

static void raw(struct out *o, struct der value)
{
    for (size_t i = 0; i < value.n; ++i) {
        uint8_t c = value.p[i];
        if (c < 0x20 || c == 0x7f) {
            text(o, "\\");
            hex(o, c, true, 2);
        } else {
            put(o, (const char *)&c, 1);
        }
    }
}

static bool general_name(struct out *o, unsigned tag, struct der value)
{
    switch (tag) {
        case 0xa0: {
            struct der type, wrapped, inner;
            unsigned inner_tag;
            if (!take(&value, 0x06, &type) || !take(&value, 0xa0, &wrapped) || value.n ||
                !take_any(&wrapped, &inner_tag, &inner) || wrapped.n || !valid_oid(type)) {
                return false;
            }
            const char *known = lookup(type, OTHER_NAMES, sizeof(OTHER_NAMES) / sizeof(OTHER_NAMES[0]));
            text(o, "othername: ");
            if (known) {
                text(o, known);
            } else {
                dotted(o, type);
            }
            text(o, ":");
            unsigned want = known && known[1] == 'R' ? 0x16 : 0x0c;
            if (known ? inner_tag == want : inner_tag == 0x16 || inner_tag == 0x0c) {
                raw(o, inner);
            } else {
                text(o, "<unsupported>");
            }
            return true;
        }
        case 0x81: text(o, "email:"), raw(o, value); return true;
        case 0x82: text(o, "DNS:"), raw(o, value); return true;
        case 0xa3: text(o, "X400Name:<unsupported>"); return true;
        case 0xa4: {
            struct der dn;
            if (!take(&value, 0x30, &dn) || value.n) { return false; }
            text(o, "DirName:");
            return oneline(o, dn);
        }
        case 0xa5: text(o, "EdiPartyName:<unsupported>"); return true;
        case 0x86: text(o, "URI:"), raw(o, value); return true;
        case 0x87:
            text(o, "IP Address:");
            if (value.n == 4) {
                for (unsigned i = 0; i < 4; ++i) {
                    if (i) { text(o, "."); }
                    decimal(o, value.p[i]);
                }
            } else if (value.n == 16) {
                for (unsigned i = 0; i < 16; i += 2) {
                    if (i) { text(o, ":"); }
                    hex(o, (unsigned)value.p[i] << 8 | value.p[i + 1], true, 1);
                }
            } else {
                text(o, "<invalid length=");
                decimal(o, value.n);
                text(o, ">");
            }
            return true;
        case 0x88:
            if (!valid_oid(value)) { return false; }
            text(o, "Registered ID:");
            dotted(o, value);
            return true;
    }
    return false;
}

static bool extension(struct out *o, struct der ext)
{
    struct der oid, critical, value;
    bool is_critical = false;
    if (!take(&ext, 0x06, &oid) || !valid_oid(oid)) { return false; }
    if (take(&ext, 0x01, &critical)) {
        if (critical.n != 1) { return false; }
        is_critical = critical.p[0] != 0;
    }
    if (!take(&ext, 0x04, &value) || ext.n) { return false; }
    bool constraints = same(oid, "\x55\x1d\x13", 3), alternative = same(oid, "\x55\x1d\x11", 3);
    if (!constraints && !alternative) { return true; }
    text(o, constraints ? "            X509v3 Basic Constraints: " : "            X509v3 Subject Alternative Name: ");
    text(o, is_critical ? "critical\n                " : "\n                ");
    struct der body;
    if (!take(&value, 0x30, &body) || value.n) { return false; }
    if (constraints) {
        struct der flag, length;
        bool ca = false;
        if (take(&body, 0x01, &flag)) {
            if (flag.n != 1) { return false; }
            ca = flag.p[0] != 0;
        }
        text(o, ca ? "CA:TRUE" : "CA:FALSE");
        if (take(&body, 0x02, &length)) {
            bool negative;
            struct der m;
            if (!integer(length, &negative, &m) || negative || m.n > 8) { return false; }
            text(o, ", pathlen:");
            decimal(o, unsigned_value(m));
        }
        if (body.n) { return false; }
    } else {
        for (bool first = true; body.n; first = false) {
            unsigned tag;
            struct der item;
            if (!take_any(&body, &tag, &item)) { return false; }
            if (!first) { text(o, ", "); }
            if (!general_name(o, tag, item)) { return false; }
        }
    }
    text(o, "\n");
    return true;
}

static bool print(const uint8_t *der, size_t bytes, struct out *o)
{
    struct der all = {der, bytes}, cert, tbs, outer_algorithm, signature, version, value;
    if (!der || !take(&all, 0x30, &cert)) { return false; }
    size_t cert_bytes = (size_t)(all.p - der);
    if (!take(&cert, 0x30, &tbs) || !take(&cert, 0x30, &outer_algorithm) || !take(&cert, 0x03, &signature) || cert.n) {
        return false;
    }
    uint64_t number = 0;
    if (take(&tbs, 0xa0, &version)) {
        bool negative;
        struct der m;
        if (!take(&version, 0x02, &value) || version.n || !integer(value, &negative, &m) || negative || m.n > 1 ||
            (number = unsigned_value(m)) > 2) {
            return false;
        }
    }
    text(o, "Certificate:\n    Data:\n        Version: ");
    decimal(o, number + 1);
    text(o, " (0x");
    hex(o, number, false, 1);
    text(o, ")\n");
    struct der serial_number, algorithm_id, issuer, validity, subject, spki;
    if (!take(&tbs, 0x02, &serial_number) || !serial(o, serial_number)) { return false; }
    algorithm_id = tbs;
    if (!take(&tbs, 0x30, &value)) { return false; }
    algorithm_id.n = (size_t)(tbs.p - algorithm_id.p);
    if (!algorithm(o, algorithm_id, "        Signature Algorithm: ") || !take(&tbs, 0x30, &issuer)) { return false; }
    text(o, "        Issuer: ");
    if (!name(o, issuer) || !take(&tbs, 0x30, &validity)) { return false; }
    text(o, "\n        Validity\n            Not Before: ");
    if (!time_value(o, &validity)) { return false; }
    text(o, "            Not After : ");
    if (!time_value(o, &validity) || validity.n || !take(&tbs, 0x30, &subject)) { return false; }
    text(o, "        Subject: ");
    if (!name(o, subject) || !take(&tbs, 0x30, &spki)) { return false; }
    text(o, "\n");
    if (!public_key(o, spki)) { return false; }
    /* The optional unique identifiers, which ucert does not print. */
    if (peek(tbs, 0x81) && !take(&tbs, 0x81, &value)) { return false; }
    if (peek(tbs, 0x82) && !take(&tbs, 0x82, &value)) { return false; }
    struct der wrapper, list;
    if (take(&tbs, 0xa3, &wrapper)) {
        if (!take(&wrapper, 0x30, &list) || wrapper.n || !list.n) { return false; }
        text(o, "        X509v3 extensions:\n");
        while (list.n) {
            struct der ext;
            if (!take(&list, 0x30, &ext) || !extension(o, ext)) { return false; }
        }
    }
    if (tbs.n || !signature.n || signature.p[0] > 7) { return false; }
    struct sha256 hash;
    uint8_t digest[32];
    sha256_init(&hash);
    sha256_update(&hash, der, cert_bytes);
    sha256_final(&hash, digest);
    text(o, "sha256 Fingerprint=");
    for (unsigned i = 0; i < 32; ++i) {
        hex(o, digest[i], true, 2);
        text(o, i == 31 ? "\n" : ":");
    }
    return true;
}

bool x509_info_print(const uint8_t *der, size_t bytes, x509_info_write write, void *context)
{
    /* A dry run first: a malformed certificate writes nothing. */
    struct out o;
    o = (struct out){.ok = true};
    if (!write || !print(der, bytes, &o)) { return false; }
    o = (struct out){.write = write, .context = context, .ok = true};
    bool ok = print(der, bytes, &o);
    flush(&o);
    return ok && o.ok;
}

static int base64_value(char c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A'
        : c >= 'a' && c <= 'z'  ? c - 'a' + 26
        : c >= '0' && c <= '9'  ? c - '0' + 52
        : c == '+'              ? 62
        : c == '/'              ? 63
                                : -1;
}

static const char *find(const char *text, size_t bytes, const char *word)
{
    size_t n = 0;
    while (word[n]) { ++n; }
    for (size_t at = 0; at + n <= bytes; ++at) {
        size_t i = 0;
        while (i < n && text[at + i] == word[i]) { ++i; }
        if (i == n) { return text + at; }
    }
    return NULL;
}

size_t x509_info_pem(const char *text, size_t bytes, uint8_t *out, size_t cap)
{
    static const char begin[] = "-----BEGIN CERTIFICATE-----", end[] = "-----END CERTIFICATE-----";
    const char *start = text ? find(text, bytes, begin) : NULL;
    if (!start || !out) { return 0; }
    start += sizeof(begin) - 1;
    const char *stop = find(start, bytes - (size_t)(start - text), end);
    if (!stop) { return 0; }
    size_t used = 0;
    unsigned count = 0, padding = 0;
    bool finished = false;
    uint32_t group = 0;
    for (const char *p = start; p < stop; ++p) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { continue; }
        int v = base64_value(c);
        if (c == '=') {
            ++padding;
            v = 0;
        } else if (v < 0 || padding || finished) {
            return 0;
        }
        group = group << 6 | (uint32_t)v;
        if (++count < 4) { continue; }
        if (padding > 2) { return 0; }
        for (unsigned i = 0; i < 3 - padding; ++i) {
            if (used == cap) { return 0; }
            out[used++] = (uint8_t)(group >> (16 - 8 * i));
        }
        count = 0;
        group = 0;
        if (padding) { finished = true; }
    }
    if (count || (padding && !finished)) { return 0; }
    return used;
}
