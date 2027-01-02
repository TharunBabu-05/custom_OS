/* Passwords and passphrases (task 710); see pwgen.h. Entropy is computed
 * in fixed point: probabilities in 2^-56 units with 128-bit products,
 * and log2 by repeated squaring. */
#include "pwgen.h"

__extension__ typedef unsigned __int128 pw_u128;

enum { WORD_COUNT = 256 };
/* An original list of short, concrete English words, sorted. */
static const char *const words[WORD_COUNT] = {
    "acorn",  "anchor", "ant",    "apple",  "arrow",  "axe",    "bagel",  "bat",     "beach",  "bean",   "bear",
    "bee",    "bell",   "bench",  "berry",  "bird",   "bison",  "boat",   "book",    "boot",   "bottle", "bowl",
    "box",    "bread",  "brick",  "brook",  "broom",  "brush",  "bucket", "butter",  "button", "cable",  "cake",
    "calf",   "camel",  "candle", "candy",  "canoe",  "canyon", "card",   "carrot",  "cat",    "cave",   "chair",
    "chalk",  "cheese", "cherry", "clam",   "cliff",  "clock",  "cloud",  "cobra",   "coin",   "comb",   "coral",
    "corn",   "cow",    "crab",   "crane",  "cream",  "creek",  "crow",   "cup",     "date",   "deer",   "delta",
    "desert", "desk",   "dog",    "door",   "dove",   "drum",   "duck",   "dune",    "eagle",  "eel",    "elk",
    "emu",    "fence",  "field",  "fig",    "finch",  "fish",   "flag",   "flame",   "flea",   "flour",  "flute",
    "forest", "fork",   "fox",    "frog",   "frost",  "garden", "gate",   "glacier", "glove",  "goat",   "goose",
    "grape",  "grass",  "grove",  "hammer", "hare",   "harp",   "hawk",   "helmet",  "hen",    "hill",   "honey",
    "hook",   "horse",  "island", "jam",    "jar",    "jay",    "kettle", "key",     "kite",   "kiwi",   "koala",
    "ladder", "lake",   "lamb",   "lamp",   "lark",   "leaf",   "lemon",  "lens",    "lime",   "lion",   "llama",
    "lock",   "lynx",   "mango",  "map",    "marsh",  "mask",   "meadow", "melon",   "mint",   "mirror", "mole",
    "moon",   "moose",  "moss",   "moth",   "mouse",  "mule",   "nail",   "needle",  "net",    "nut",    "oat",
    "ocean",  "olive",  "onion",  "otter",  "owl",    "pan",    "panda",  "pasta",   "peach",  "pear",   "pebble",
    "pen",    "pencil", "pepper", "piano",  "pie",    "pig",    "pillow", "pine",    "pipe",   "planet", "plate",
    "plum",   "pond",   "pony",   "pot",    "puma",   "quilt",  "rabbit", "radio",   "rain",   "rake",   "ram",
    "rat",    "raven",  "reef",   "rice",   "river",  "robin",  "rock",   "rope",    "rose",   "ruler",  "sail",
    "salad",  "salt",   "sand",   "saw",    "scarf",  "seal",   "shark",  "sheep",   "shelf",  "shoe",   "shore",
    "sky",    "sloth",  "snail",  "snake",  "snow",   "sock",   "soup",   "spoon",   "spring", "squid",  "stamp",
    "star",   "stone",  "stool",  "storm",  "stream", "sugar",  "sun",    "swan",    "table",  "tea",    "tent",
    "thorn",  "tide",   "tiger",  "toad",   "toast",  "towel",  "tray",   "tree",    "trout",  "tulip",  "tuna",
    "valley", "violin", "wagon",  "wasp",   "wave",   "whale",  "wheel",  "whistle", "willow", "wind",   "wolf",
    "worm",   "yak",    "zebra",
};

static const char *const class_characters[PW_CLASSES] = {
    "abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ", "0123456789", "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"};
static const char ambiguous[] = "B8G6I1l0OQDS5Z2";

void pw_source_init(struct pw_source *s, pw_random random, void *context)
{
    s->random = random;
    s->context = context;
    s->left = 0;
}

static bool next_byte(struct pw_source *s, unsigned char *out)
{
    if (!s->left) {
        if (!s->random(s->context, s->pool, PW_POOL)) { return false; }
        s->left = PW_POOL;
    }
    unsigned at = PW_POOL - s->left--;
    *out = s->pool[at];
    s->pool[at] = 0;
    return true;
}

bool pw_uniform(struct pw_source *s, uint64_t limit, uint32_t *value)
{
    if (!limit || limit > (1ull << 32)) { return false; }
    unsigned bytes = 1;
    while (bytes < 4 && limit > (1ull << (8 * bytes))) { ++bytes; }
    const uint64_t floor = (1ull << (8 * bytes)) % limit;
    for (unsigned attempt = 0; attempt < PW_REJECTS; ++attempt) {
        uint64_t draw = 0;
        for (unsigned i = 0; i < bytes; ++i) {
            unsigned char byte;
            if (!next_byte(s, &byte)) { return false; }
            draw = draw << 8 | byte;
        }
        if (draw >= floor) {
            *value = (uint32_t)(draw % limit);
            return true;
        }
    }
    return false;
}

static bool is_ambiguous(char c)
{
    for (const char *a = ambiguous; *a; ++a) {
        if (*a == c) { return true; }
    }
    return false;
}

bool pw_alphabet(struct pw_alphabet *a, unsigned classes, bool unambiguous)
{
    a->size = 0;
    a->classes = classes;
    if (!classes || classes >= 1u << PW_CLASSES) { return false; }
    for (unsigned c = 0; c < PW_CLASSES; ++c) {
        if (!(classes & 1u << c)) { continue; }
        for (const char *at = class_characters[c]; *at; ++at) {
            if (unambiguous && is_ambiguous(*at)) { continue; }
            a->characters[a->size] = *at;
            a->class_of[a->size++] = (unsigned char)c;
        }
    }
    return true;
}

static unsigned class_count(unsigned classes)
{
    unsigned n = 0;
    for (; classes; classes &= classes - 1) { ++n; }
    return n;
}

static bool valid_length(const struct pw_alphabet *a, unsigned length)
{ return a->size && length >= class_count(a->classes) && length <= PW_LENGTH_MAX; }

bool pw_password(struct pw_source *s, const struct pw_alphabet *a, unsigned length, char *out)
{
    if (!valid_length(a, length)) { return false; }
    for (unsigned attempt = 0; attempt < PW_RETRIES; ++attempt) {
        unsigned seen = 0;
        for (unsigned i = 0; i < length; ++i) {
            uint32_t k;
            if (!pw_uniform(s, a->size, &k)) {
                for (unsigned j = 0; j < i; ++j) { out[j] = 0; }
                return false;
            }
            out[i] = a->characters[k];
            seen |= 1u << a->class_of[k];
        }
        out[length] = 0;
        if (seen == a->classes) { return true; }
    }
    for (unsigned j = 0; j < length; ++j) { out[j] = 0; }
    return false;
}

static const uint64_t one = 1ull << 56;

static uint64_t multiply(uint64_t a, uint64_t b) { return (uint64_t)((pw_u128)a * b >> 56); }

static uint64_t power(uint64_t base, unsigned exponent)
{
    uint64_t result = one;
    for (; exponent; exponent >>= 1) {
        if (exponent & 1) { result = multiply(result, base); }
        base = multiply(base, base);
    }
    return result;
}

/* log2(x / 2^scale) for x > 0, in 2^-40 bits: 16 more than the result
 * keeps, so that a length times a truncated log2 still rounds right. */
enum { LOG_SHIFT = 40 };
static int64_t log2_fixed(uint64_t x, int scale)
{
    int64_t whole = 56 - scale;
    while (x >= 2 * one) {
        x >>= 1;
        ++whole;
    }
    while (x < one) {
        x <<= 1;
        --whole;
    }
    int64_t bits = whole * ((int64_t)1 << LOG_SHIFT);
    for (unsigned bit = LOG_SHIFT; bit--;) {
        x = multiply(x, x);
        if (x >= 2 * one) {
            x >>= 1;
            bits += (int64_t)1 << bit;
        }
    }
    return bits;
}

static uint64_t result_bits(int64_t bits)
{
    bits += (int64_t)1 << (LOG_SHIFT - PW_BITS_SHIFT - 1);
    return bits < 0 ? 0 : (uint64_t)bits >> (LOG_SHIFT - PW_BITS_SHIFT);
}

bool pw_password_bits(const struct pw_alphabet *a, unsigned length, uint64_t *bits)
{
    if (!valid_length(a, length)) { return false; }
    unsigned sizes[PW_CLASSES] = {0};
    for (unsigned i = 0; i < a->size; ++i) { ++sizes[a->class_of[i]]; }
    /* The share of all size^length strings that hold every class. */
    int64_t share = 0;
    for (unsigned subset = 0; subset < 1u << PW_CLASSES; ++subset) {
        if (subset & ~a->classes) { continue; }
        unsigned removed = 0;
        for (unsigned c = 0; c < PW_CLASSES; ++c) { removed += subset & 1u << c ? sizes[c] : 0; }
        uint64_t term = power(((uint64_t)(a->size - removed) << 56) / a->size, length);
        share += class_count(subset) & 1 ? -(int64_t)term : (int64_t)term;
    }
    if (share <= 0) { return false; }
    *bits = result_bits((int64_t)length * log2_fixed(a->size, 0) + log2_fixed((uint64_t)share, 56));
    return true;
}

unsigned pw_word_count(void) { return WORD_COUNT; }

const char *pw_word(unsigned index) { return index < WORD_COUNT ? words[index] : 0; }

bool pw_passphrase(struct pw_source *s, unsigned count, const char *separator, char *out, size_t capacity)
{
    size_t used = 0;
    bool ok = count && count <= PW_WORDS_MAX && capacity;
    for (unsigned w = 0; ok && w < count; ++w) {
        uint32_t k;
        ok = pw_uniform(s, WORD_COUNT, &k);
        for (const char *at = separator; ok && w && *at; ++at) {
            ok = used + 1 < capacity;
            if (ok) { out[used++] = *at; }
        }
        for (const char *at = ok ? words[k] : ""; ok && *at; ++at) {
            ok = used + 1 < capacity;
            if (ok) { out[used++] = *at; }
        }
    }
    if (!ok) {
        for (size_t i = 0; i < used; ++i) { out[i] = 0; }
        used = 0;
    }
    if (capacity) { out[used] = 0; }
    return ok;
}

bool pw_passphrase_bits(unsigned count, uint64_t *bits)
{
    if (!count || count > PW_WORDS_MAX) { return false; }
    *bits = result_bits((int64_t)count * log2_fixed(WORD_COUNT, 0));
    return true;
}

size_t pw_format_bits(uint64_t bits, char out[24])
{
    uint64_t tenths = (bits * 10 + (1ull << (PW_BITS_SHIFT - 1))) >> PW_BITS_SHIFT;
    char digits[24];
    unsigned n = 0;
    digits[n++] = (char)('0' + tenths % 10);
    digits[n++] = '.';
    tenths /= 10;
    do {
        digits[n++] = (char)('0' + tenths % 10);
        tenths /= 10;
    } while (tenths);
    for (unsigned i = 0; i < n; ++i) { out[i] = digits[n - 1 - i]; }
    out[n] = 0;
    return n;
}
