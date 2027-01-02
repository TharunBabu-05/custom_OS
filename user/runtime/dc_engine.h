#ifndef OUROS_DC_ENGINE_H
#define OUROS_DC_ENGINE_H
/* The dc calculator (task 670): integers of any size (to BN_LIMBS * 32
 * bits) on a stack of 64, registers a-z, input and output radix 2..16.
 * Commands: + - * / % ~ ^ | v, p n f, c d r z, s l, i o I O, k K, q, #.
 * Fractions, strings and macros are not supported. */
#include "bigint.h"

typedef bool (*dc_write)(void *context, const char *data, size_t bytes);
enum { DC_STACK = 64, DC_LINE = 70 };
struct dc {
    struct bn stack[DC_STACK], registers[26];
    bool register_set[26];
    unsigned depth, input_radix, output_radix;
    bool quit;
    dc_write out, errors;
    void *context;
    /* A number being read; it may continue in the next piece of input. */
    char digits[1600];
    size_t digit_count;
    bool negative, in_number, in_comment;
    char pending_command;
};
void dc_init(struct dc *, dc_write out, dc_write errors, void *context);
/* Runs a piece of program text. Returns false on an output failure. */
bool dc_run(struct dc *, const char *text, size_t bytes);
/* Ends the program (finishes a number in progress). */
bool dc_end(struct dc *);
#endif
