/* upwgen (task 710): rejection sampling without modulo bias, passwords,
 * passphrases and entropy. Passwords and word indices come from Python
 * running the same sampler on the same SplitMix64 byte stream; entropies
 * are math.log2 of the exact count, by inclusion and exclusion over
 * Python integers. */
#include "pwgen.h"
#include <stdio.h>
#include <string.h>

struct splitmix {
    uint64_t state;
    unsigned char bytes[8];
    unsigned left;
    unsigned long delivered;
};
static uint64_t splitmix_next(struct splitmix *s)
{
    uint64_t z = (s->state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
/* The little-endian bytes of successive outputs, as one stream. */
static bool splitmix_random(void *context, void *buffer, size_t bytes)
{
    struct splitmix *s = context;
    unsigned char *out = buffer;
    for (size_t i = 0; i < bytes; ++i) {
        if (!s->left) {
            uint64_t v = splitmix_next(s);
            for (unsigned k = 0; k < 8; ++k) { s->bytes[k] = (unsigned char)(v >> (8 * k)); }
            s->left = 8;
        }
        out[i] = s->bytes[8 - s->left--];
    }
    s->delivered += bytes;
    return true;
}

/* Every value of width bytes once, in order, big-endian. */
struct counter {
    unsigned width;
    uint64_t next, end;
    unsigned shift;
};
static bool counter_random(void *context, void *buffer, size_t bytes)
{
    struct counter *c = context;
    unsigned char *out = buffer;
    for (size_t i = 0; i < bytes; ++i) {
        if (!c->shift) {
            if (c->next == c->end) { return false; }
            c->shift = c->width;
            ++c->next;
        }
        out[i] = (unsigned char)((c->next - 1) >> (8 * --c->shift));
    }
    return true;
}

static bool constant_random(void *context, void *buffer, size_t bytes)
{
    memset(buffer, *(const unsigned char *)context, bytes);
    return true;
}
static bool failing_random(void *context, void *buffer, size_t bytes)
{
    (void)context;
    (void)buffer;
    (void)bytes;
    return false;
}

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

/* Draws every value of width bytes exactly once: each residue below
 * limit must come out equally often and 2^(8 width) mod limit draws must
 * be refused. The source is sized so the pool never reads past the end. */
static void exhaustive(const char *name, unsigned width, uint64_t limit)
{
    static unsigned counts[70000];
    struct counter c = {width, 0, 1ull << (8 * width), 0};
    struct pw_source s;
    pw_source_init(&s, counter_random, &c);
    memset(counts, 0, sizeof(counts));
    uint64_t accepted = 0, range = 1ull << (8 * width);
    uint32_t value;
    while (accepted < range - range % limit && pw_uniform(&s, limit, &value)) {
        if (value >= limit) { break; }
        ++counts[value];
        ++accepted;
    }
    bool ok = accepted == range - range % limit && c.next == c.end && s.left == 0;
    for (uint64_t r = 0; r < limit && ok; ++r) { ok = counts[r] == range / limit; }
    check(name, ok);
}

int main(void)
{
    /* No modulo bias: exhaustive over one- and two-byte draws. */
    exhaustive("uniform 62 of 256", 1, 62);
    exhaustive("uniform 94 of 256", 1, 94);
    exhaustive("uniform 129 of 256", 1, 129);
    exhaustive("uniform 256 of 256", 1, 256);
    exhaustive("uniform 1000 of 65536", 2, 1000);
    exhaustive("uniform 65535 of 65536", 2, 65535);
    exhaustive("uniform 257 of 65536", 2, 257);

    /* The boundary: 256 mod 62 = 8, so 7 is refused and 8 is taken. */
    struct counter c = {1, 7, 7 + PW_POOL, 0};
    struct pw_source s;
    uint32_t value = 0;
    pw_source_init(&s, counter_random, &c);
    check("boundary refused then taken", pw_uniform(&s, 62, &value) && value == 8 && s.left == PW_POOL - 2);
    const unsigned char zero = 0;
    pw_source_init(&s, constant_random, (void *)&zero);
    check("a stuck source fails", !pw_uniform(&s, 62, &value));
    check("limits", !pw_uniform(&s, 0, &value) && !pw_uniform(&s, (1ull << 32) + 1, &value));
    pw_source_init(&s, failing_random, NULL);
    check("a failing source fails", !pw_uniform(&s, 10, &value));

    /* Wider draws match Python on the same stream. */
    struct splitmix m = {9, {0}, 0, 0};
    uint32_t a = 0, b = 0, d = 0;
    pw_source_init(&s, splitmix_random, &m);
    check(
        "splitmix draws",
        pw_uniform(&s, 1000, &a) && pw_uniform(&s, 70000, &b) && pw_uniform(&s, 1ull << 32, &d) && a == 696 &&
            b == 38926 && d == 1387245154u);

    /* Alphabets. */
    struct pw_alphabet alphabet;
    check("all classes", pw_alphabet(&alphabet, 15, false) && alphabet.size == 94);
    check(
        "unambiguous",
        pw_alphabet(&alphabet, 15, true) && alphabet.size == 79 && !memchr(alphabet.characters, '0', alphabet.size) &&
            !memchr(alphabet.characters, 'l', alphabet.size) && memchr(alphabet.characters, 'L', alphabet.size));
    check(
        "default classes",
        pw_alphabet(&alphabet, PW_LOWER | PW_UPPER | PW_DIGIT, false) && alphabet.size == 62 &&
            alphabet.characters[0] == 'a' && alphabet.characters[26] == 'A' && alphabet.characters[52] == '0');
    check("no class", !pw_alphabet(&alphabet, 0, false) && !pw_alphabet(&alphabet, 16, false));

    /* Passwords, against Python. */
    const struct {
        uint64_t seed;
        unsigned classes;
        bool unambiguous;
        unsigned length;
        const char *expected;
    } passwords[] = {
        {1, 7, false, 16, "xYd0Mxalpe0ukhZ9"},
        {2, 15, false, 20, "s]5I_5#)md@GHdaD6g6R"},
        {3, 4, false, 6, "739801"},
        {4, 15, true, 4, "cL(7"},
        {5, 1, false, 12, "mnhhhvocvrzx"},
        {6, 11, true, 32, "~py]qAVd}g/Fh[V`%vV(M_^:ncVk\\*TF"},
    };
    for (unsigned i = 0; i < sizeof(passwords) / sizeof(passwords[0]); ++i) {
        char out[PW_LENGTH_MAX + 1];
        m = (struct splitmix){passwords[i].seed, {0}, 0, 0};
        pw_source_init(&s, splitmix_random, &m);
        bool ok = pw_alphabet(&alphabet, passwords[i].classes, passwords[i].unambiguous) &&
            pw_password(&s, &alphabet, passwords[i].length, out) && !strcmp(out, passwords[i].expected);
        check(passwords[i].expected, ok);
        if (!ok) { printf("  got %s\n", out); }
    }
    char out[PW_LENGTH_MAX + 1];
    pw_alphabet(&alphabet, 15, false);
    check("length below the classes", !pw_password(&s, &alphabet, 3, out));
    check("length above the maximum", !pw_password(&s, &alphabet, PW_LENGTH_MAX + 1, out));
    m = (struct splitmix){11, {0}, 0, 0};
    pw_source_init(&s, splitmix_random, &m);
    check("longest password", pw_password(&s, &alphabet, PW_LENGTH_MAX, out) && strlen(out) == PW_LENGTH_MAX);
    /* Every class appears in many short passwords. */
    bool every = true;
    for (unsigned i = 0; i < 2000 && every; ++i) {
        every = pw_password(&s, &alphabet, 4, out);
        bool lower = false, upper = false, digit = false, symbol = false;
        for (unsigned k = 0; k < 4; ++k) {
            lower |= out[k] >= 'a' && out[k] <= 'z';
            upper |= out[k] >= 'A' && out[k] <= 'Z';
            digit |= out[k] >= '0' && out[k] <= '9';
            symbol |=
                !((out[k] >= 'a' && out[k] <= 'z') || (out[k] >= 'A' && out[k] <= 'Z') ||
                  (out[k] >= '0' && out[k] <= '9'));
        }
        every = every && lower && upper && digit && symbol;
    }
    check("every class present", every);

    /* The word list: at least 256 distinct lowercase words. */
    bool words_ok = pw_word_count() == 256 && !pw_word(256);
    for (unsigned i = 0; i < pw_word_count() && words_ok; ++i) {
        const char *w = pw_word(i);
        for (const char *at = w; *at && words_ok; ++at) { words_ok = *at >= 'a' && *at <= 'z'; }
        words_ok = words_ok && strlen(w) >= 3 && (!i || strcmp(pw_word(i - 1), w) < 0);
    }
    check("word list", words_ok);

    /* Passphrases, with word indices from Python. */
    const unsigned first[] = {215, 13, 50, 89, 228, 225}, second[] = {54, 54, 149};
    char expected[512], phrase[512];
    expected[0] = 0;
    for (unsigned i = 0; i < 6; ++i) {
        if (i) { strcat(expected, "-"); }
        strcat(expected, pw_word(first[i]));
    }
    m = (struct splitmix){7, {0}, 0, 0};
    pw_source_init(&s, splitmix_random, &m);
    check("passphrase", pw_passphrase(&s, 6, "-", phrase, sizeof(phrase)) && !strcmp(phrase, expected));
    snprintf(expected, sizeof(expected), "%s %s %s", pw_word(second[0]), pw_word(second[1]), pw_word(second[2]));
    m = (struct splitmix){8, {0}, 0, 0};
    pw_source_init(&s, splitmix_random, &m);
    check("passphrase spaces", pw_passphrase(&s, 3, " ", phrase, sizeof(phrase)) && !strcmp(phrase, expected));
    m = (struct splitmix){8, {0}, 0, 0};
    pw_source_init(&s, splitmix_random, &m);
    check("passphrase too long", !pw_passphrase(&s, 3, " ", phrase, 8) && !phrase[0]);
    check(
        "passphrase counts",
        !pw_passphrase(&s, 0, "-", phrase, sizeof(phrase)) &&
            !pw_passphrase(&s, PW_WORDS_MAX + 1, "-", phrase, sizeof(phrase)));
    m = (struct splitmix){12, {0}, 0, 0};
    pw_source_init(&s, splitmix_random, &m);
    check("longest passphrase", pw_passphrase(&s, PW_WORDS_MAX, "--", phrase, sizeof(phrase)));

    /* Entropy, against Python's math.log2 of the exact count. */
    const struct {
        unsigned classes;
        bool unambiguous;
        unsigned length;
        uint64_t bits;
        const char *text;
    } entropies[] = {
        {7, false, 16, 1596812490, "95.2"},  {15, false, 16, 1754771202, "104.6"},
        {1, false, 8, 630882340, "37.6"},    {4, false, 4, 222930821, "13.3"},
        {15, false, 4, 374262276, "22.3"},   {7, true, 3, 224793617, "13.4"},
        {15, true, 20, 2104457334, "125.4"}, {3, false, 12, 1147638280, "68.4"},
        {8, false, 1, 83886080, "5.0"},      {15, false, 256, 28151744757ull, "1678.0"},
        {6, false, 2, 151370214, "9.0"},     {13, true, 30, 2981646970ull, "177.7"},
    };
    for (unsigned i = 0; i < sizeof(entropies) / sizeof(entropies[0]); ++i) {
        uint64_t bits = 0;
        char text[24];
        bool ok = pw_alphabet(&alphabet, entropies[i].classes, entropies[i].unambiguous) &&
            pw_password_bits(&alphabet, entropies[i].length, &bits);
        pw_format_bits(bits, text);
        uint64_t error = bits > entropies[i].bits ? bits - entropies[i].bits : entropies[i].bits - bits;
        ok = ok && error <= 1 && !strcmp(text, entropies[i].text);
        check(entropies[i].text, ok);
        if (!ok) { printf("  got %llu (%s), error %llu\n", (unsigned long long)bits, text, (unsigned long long)error); }
    }
    uint64_t bits = 0;
    char text[24];
    check(
        "passphrase bits",
        pw_passphrase_bits(6, &bits) && bits == 48ull << PW_BITS_SHIFT && pw_format_bits(bits, text) == 4 &&
            !strcmp(text, "48.0"));
    check("password bits refused", pw_alphabet(&alphabet, 15, false) && !pw_password_bits(&alphabet, 3, &bits));
    check(
        "format rounding",
        pw_format_bits(1ull << (PW_BITS_SHIFT - 2), text) && !strcmp(text, "0.3") && pw_format_bits(0, text) &&
            !strcmp(text, "0.0"));

    printf("%u of %u upwgen cases passed\n", total - failed, total);
    return failed != 0;
}
