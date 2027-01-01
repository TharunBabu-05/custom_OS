#ifndef OUROS_CHECKSUMS_APP_H
#define OUROS_CHECKSUMS_APP_H
/* Reads each operand (or standard input) through the cksum/sum state. */
#include "checksums.h"
#include "libc.h"
#include "text_io.h"

static inline bool ck_file(unsigned arg, struct ck_state *s)
{
    int64_t input = text_open_input(arg);
    if (input < 0) { return false; }
    ck_init(s);
    unsigned char chunk[TEXT_IO_BYTES];
    for (;;) {
        int64_t n = file_input_read(input, chunk, sizeof(chunk));
        if (n < 0) { return !file_input_finish(input, 1) && false; }
        if (!n) { break; }
        ck_update(s, chunk, (size_t)n);
    }
    return !file_input_finish(input, 0);
}
#endif
