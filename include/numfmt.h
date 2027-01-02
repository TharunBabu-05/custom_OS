#ifndef OUROS_NUMFMT_H
#define OUROS_NUMFMT_H
/* numfmt (task 694): numbers to and from SI (1000) and IEC (1024)
 * suffixes as GNU coreutils 9.0 numfmt does, in exact fractions on
 * lib/bigint.c instead of long double. The rules followed:
 *  - input: [-]DIGITS[.DIGITS] with at most 27 significant digits in each
 *    part, then with --from a suffix K M G T P E Z Y (iec-i wants an 'i'
 *    after it, auto takes one to mean 1024);
 *  - unscaled output keeps the input's decimals (none after a suffix) and
 *    refuses values whose integer digits and decimals exceed 18;
 *  - scaled output divides by the base while the value is at least the
 *    base, rounds (to a tenth below 10), moves up a power if rounding
 *    reached the base, and prints one decimal below 10 with a suffix;
 *  - rounding is up, down, from-zero (the default), towards-zero or
 *    nearest (half away from zero), and printing rounds half to even.
 * The messages are GNU's, without the program name. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum nf_scale { NF_NONE, NF_SI, NF_IEC, NF_IEC_I, NF_AUTO };
enum nf_round { NF_UP, NF_DOWN, NF_FROM_ZERO, NF_TOWARDS_ZERO, NF_NEAREST };
enum nf_status { NF_OK, NF_INVALID };
enum { NF_OUTPUT_BYTES = 256 };

struct nf_options {
    enum nf_scale from, to; /* from may be NF_AUTO; to may not */
    enum nf_round round;
    int padding; /* 0: pad to the field's width when it starts with blanks; < 0 aligns left */
    const char *suffix; /* appended on output and removed from input; NULL for none */
    uint64_t from_unit, to_unit;
};

void nf_defaults(struct nf_options *);
/* Converts one field (leading blanks allowed) into out (NF_OUTPUT_BYTES),
 * or writes GNU's error message there and returns NF_INVALID. */
enum nf_status nf_convert(const struct nf_options *, const char *field, size_t bytes, char *out);

typedef bool (*nf_write)(void *context, const char *data, size_t bytes);
/* One line: its first field (leading blanks and the word after them) is
 * converted and the rest kept. On NF_INVALID the message is in error. */
enum nf_status nf_line(
    const struct nf_options *, const char *line, size_t bytes, nf_write, void *context, char error[NF_OUTPUT_BYTES]);
/* Parses the names GNU accepts for --from, --to and --round. */
bool nf_scale_name(const char *name, bool input, enum nf_scale *);
bool nf_round_name(const char *name, enum nf_round *);
#endif
