#ifndef OUROS_SORTKEY_H
#define OUROS_SORTKEY_H
/* sort and uniq comparisons (task 695), as GNU coreutils 9.0 makes them in
 * the C locale. sort: -k POS1[,POS2] keys with the b, f, n and r
 * modifiers, -t separators, global -b -f -n -r, -s (no last-resort whole
 * line comparison) and -u, with GNU's key inheritance. -n compares numbers
 * as strings (gnulib strnumcmp): any length, a leading '-', a '.' fraction.
 * uniq: -f fields, -s characters, -w characters compared, -i case. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SK_KEYS = 8 };
#define SK_WHOLE SIZE_MAX

struct sk_key {
    size_t sword, schar; /* zero-based; sword SK_WHOLE starts at the line */
    size_t eword, echar; /* eword SK_WHOLE ends at the line's end; echar 0 is the field's end */
    bool skip_start, skip_end, fold, numeric, reverse;
};

struct sk_order {
    struct sk_key keys[SK_KEYS], global;
    unsigned count;
    int tab; /* the -t separator, or -1 for blank-separated fields */
    bool unique, stable;
};

void sk_init(struct sk_order *);
/* A global option letter: b, f, n, r, s or u. False for any other. */
bool sk_flag(struct sk_order *, char letter);
/* A -k argument; returns NULL, or GNU's reason it is invalid. */
const char *sk_key(struct sk_order *, const char *spec);
/* One command-line argument that starts with '-': flags such as "-nru",
 * "-t:" or "-t" ":", "-k2,2n" or "-k" "2,2n". *took_next says whether next
 * was used. Returns NULL, or what is wrong. */
const char *sk_argument(struct sk_order *, const char *arg, const char *next, bool *took_next);
/* Applies GNU's inheritance of global options, once all are read. */
void sk_finish(struct sk_order *);
/* <0, 0 or >0 as GNU sort orders line a before, with or after line b. */
int sk_compare(const struct sk_order *, const char *a, size_t an, const char *b, size_t bn);
/* A stable merge sort of count indices; temp holds count more. */
typedef int (*sk_less)(void *context, uint32_t a, uint32_t b);
void sk_merge_sort(uint32_t *index, uint32_t *temp, size_t count, sk_less compare, void *context);

struct uq_options {
    size_t skip_fields, skip_chars, check_chars; /* check_chars SIZE_MAX compares all */
    bool ignore_case, counts, repeated, single;
};
void uq_init(struct uq_options *);
/* As sk_argument, for uniq's -c -d -u -i, -f N, -s N and -w N. */
const char *uq_argument(struct uq_options *, const char *arg, const char *next, bool *took_next);
/* Does uniq treat the two lines as the same? */
bool uq_same(const struct uq_options *, const char *a, size_t an, const char *b, size_t bn);
#endif
