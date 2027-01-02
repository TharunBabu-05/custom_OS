#ifndef OUROS_PWGEN_H
#define OUROS_PWGEN_H
/* Passwords and passphrases (task 710) from a random byte source, with
 * no modulo bias, and the entropy of what is generated, in fixed point. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    PW_LOWER = 1,
    PW_UPPER = 2,
    PW_DIGIT = 4,
    PW_SYMBOL = 8,
    PW_CLASSES = 4,
    PW_LENGTH_MAX = 256,
    PW_WORDS_MAX = 64,
    PW_POOL = 64, /* bytes asked of the source at once (UOS_RANDOM_MAX) */
    PW_REJECTS = 1000, /* draws of one value before the source is judged broken */
    PW_RETRIES = 10000 /* passwords drawn before one holds every class */
};
enum { PW_BITS_SHIFT = 24 }; /* entropy values are in units of 2^-24 bits */

/* Fills buffer with bytes random bytes: false on a failure. */
typedef bool (*pw_random)(void *context, void *buffer, size_t bytes);

struct pw_source {
    pw_random random;
    void *context;
    unsigned left;
    unsigned char pool[PW_POOL];
};

struct pw_alphabet {
    unsigned size, classes;
    char characters[96];
    unsigned char class_of[96]; /* index 0-3 of each character's class */
};

void pw_source_init(struct pw_source *, pw_random, void *context);
/* A uniform value below limit (1 to 2^32): the fewest whole bytes that
 * cover limit are drawn, and a draw below 2^bits mod limit is refused,
 * so every residue has the same number of accepted draws. */
bool pw_uniform(struct pw_source *, uint64_t limit, uint32_t *value);

/* The characters of the classes (a mask of PW_LOWER to PW_SYMBOL), each
 * class in ASCII order; without pwgen's ambiguous "B8G6I1l0OQDS5Z2" if
 * unambiguous. false if no class is chosen. */
bool pw_alphabet(struct pw_alphabet *, unsigned classes, bool unambiguous);
/* A password of length characters (at least one per class, at most
 * PW_LENGTH_MAX), each uniform over the alphabet; redrawn whole until
 * every class appears, so it is uniform over such passwords. */
bool pw_password(struct pw_source *, const struct pw_alphabet *, unsigned length, char *out);
/* log2 of the number of passwords pw_password can return, by inclusion
 * and exclusion over the classes, in 2^-24 bits. */
bool pw_password_bits(const struct pw_alphabet *, unsigned length, uint64_t *bits);

unsigned pw_word_count(void);
const char *pw_word(unsigned index);
/* words words (1 to PW_WORDS_MAX) from the built-in list, each uniform,
 * joined by separator. false if out is too small. */
bool pw_passphrase(struct pw_source *, unsigned words, const char *separator, char *out, size_t capacity);
bool pw_passphrase_bits(unsigned words, uint64_t *bits);

/* bits as a decimal rounded to one place, such as "95.3". */
size_t pw_format_bits(uint64_t bits, char out[24]);
#endif
