#ifndef OUROS_SED_ENGINE_H
#define OUROS_SED_ENGINE_H
/* The stream editor behind sed (task 622), independent of files so host
 * tests can drive it.
 *
 * Commands: s y d D p P n N q = a i c h H g G x b t : { } and # comments.
 * Addresses: a line number, $, /RE/ or \cREc, ranges and !. The s command
 * takes g, p, a number and I, with & and \1-\9 in the replacement. An empty
 * RE reuses the last one used. r, w and l are not supported. */
#include "regex.h"
#include <stdbool.h>
#include <stddef.h>

enum {
    SED_COMMANDS = 256,
    SED_REGEXES = 64,
    SED_TEXT_BYTES = 16384,
    SED_SPACE_BYTES = 16384,
    SED_LINE_BYTES = 4096,
    SED_DEPTH = 32
};
enum { SED_EXTENDED = 1, SED_QUIET = 2 };

struct sed_address {
    unsigned char kind; /* 0 none, 1 line, 2 last, 3 regex */
    unsigned long line;
    int regex;
};
struct sed_command {
    struct sed_address first, second;
    bool negate, active;
    char name;
    int regex, nth, target;
    bool global, print;
    unsigned text, text_bytes;
    unsigned char map[256];
};

/* Reads the next input line without its newline into line (capacity
 * SED_LINE_BYTES). Returns 1 for a line, 0 at the end and -1 on an error. */
typedef int (*sed_read)(void *context, char *line, size_t *bytes);
typedef bool (*sed_write)(void *context, const char *data, size_t bytes);

struct sed {
    struct sed_command commands[SED_COMMANDS];
    unsigned count, regex_count, text_used;
    int flags, last_regex;
    regex_t regexes[SED_REGEXES];
    char text[SED_TEXT_BYTES];
    char error[96];
    /* Execution state. */
    char space[SED_SPACE_BYTES + 1], hold[SED_SPACE_BYTES + 1], next[SED_LINE_BYTES + 1];
    size_t space_bytes, hold_bytes, next_bytes;
    unsigned long line;
    bool have_next, input_done, replaced;
    int failure; /* 1 for input or output, 2 for the pattern space or a missing RE */
    /* Commands executed per run before failing, or 0 for no limit: a script
     * may loop forever, as with sed elsewhere. Fuzzing sets a limit. */
    unsigned long step_limit, steps;
    unsigned appends[SED_COMMANDS], append_count;
    sed_read read;
    sed_write write;
    void *context;
};

/* Compiles script (commands separated by newlines or ';'). Returns false and
 * sets sed->error on a syntax error. */
bool sed_compile(struct sed *, const char *script, int flags);
/* Runs the script over the input. Returns 0, 1 on a read or write error, or
 * 2 when the pattern space would overflow (with sed->error set). */
int sed_run(struct sed *, sed_read, sed_write, void *context);
void sed_free(struct sed *);
#endif
