#include "text_io.h"
#include <stdbool.h>

static bool whitespace(unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static void decimal(char *out, size_t *at, uint64_t value)
{
    char digits[20];
    unsigned n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (n) { out[(*at)++] = digits[--n]; }
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char path[256], output[63];
    enum { LINES = 1, WORDS = 2, BYTES = 4 };
    unsigned selected = 0;
    bool have_path = false;
    for (unsigned i = 1; i < argc; ++i) {
        char arg[256];
        if (uos_arg(i, arg, sizeof(arg)) <= 0 || have_path) { goto usage; }
        if (arg[0] == '-' && arg[1]) {
            for (unsigned j = 1; arg[j]; ++j) {
                unsigned flag = arg[j] == 'l' ? LINES : arg[j] == 'w' ? WORDS : arg[j] == 'c' ? BYTES : 0;
                if (!flag) { goto usage; }
                selected |= flag;
            }
        } else {
            size_t length = uos_length(arg);
            for (size_t j = 0; j <= length; ++j) { path[j] = arg[j]; }
            have_path = true;
        }
    }
    if (!selected) { selected = LINES | WORDS | BYTES; }
    int64_t input = file_input_open(have_path ? path : NULL);
    if (input < 0) {
        uos_puts("wc: cannot open input\n");
        return 2;
    }
    unsigned char chunk[512];
    uint64_t lines = 0, words = 0, bytes = 0;
    bool in_word = false;
    for (;;) {
        int64_t n = file_input_read(input, chunk, sizeof(chunk));
        if (n < 0) {
            uos_puts("wc: read failed\n");
            return file_input_finish(input, 2);
        }
        if (!n) { break; }
        bytes += (uint64_t)n;
        for (int64_t i = 0; i < n; ++i) {
            unsigned char c = chunk[i];
            if (c == '\n') { ++lines; }
            bool word = !whitespace(c);
            if (word && !in_word) { ++words; }
            in_word = word;
        }
    }
    size_t at = 0;
    const uint64_t values[] = {lines, words, bytes};
    for (unsigned i = 0; i < 3; ++i) {
        if (!(selected & (1u << i))) { continue; }
        if (at) { output[at++] = ' '; }
        decimal(output, &at, values[i]);
    }
    output[at++] = '\n';
    return file_input_finish(input, text_write(output, at) ? 0 : 2);
usage:
    uos_puts("Usage: wc [-lwc] [file|-]\n");
    return 2;
}
