/* shuf [-n COUNT] [-s SEED] [FILE] | -e ARG... | -i LO-HI (task 668):
 * a random permutation of the input lines, the arguments or a range of at
 * most 65,536 numbers. -s makes the order reproducible. */
#include "libc.h"
#include "shuffle.h"
#include "text_io.h"

enum { SHUF_BYTES = 65536, SHUF_ITEMS = 65536 };

static char text[SHUF_BYTES];
static uint32_t start[SHUF_ITEMS], length[SHUF_ITEMS], order[SHUF_ITEMS];

static int usage(void)
{
    uos_puts("Usage: shuf [-n COUNT] [-s SEED] [FILE] | -e ARG... | -i LO-HI\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, count = 0;
    unsigned long limit = ~0ul;
    bool seeded = false, words = false, range = false;
    uint64_t seed = 0, low = 0;
    size_t used = 0;
    char arg[32];
    for (; at < argc && !words; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        char *end;
        if (!strcmp(arg, "-e")) {
            words = true;
        } else if (!strcmp(arg, "-n") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            limit = strtoul(arg, &end, 10);
            if (*end) { return usage(); }
        } else if (!strcmp(arg, "-s") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            seed = strtoull(arg, &end, 10);
            seeded = !*end;
            if (!seeded) { return usage(); }
        } else if (!strcmp(arg, "-i") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            low = strtoull(arg, &end, 10);
            if (*end != '-') { return usage(); }
            uint64_t high = strtoull(end + 1, &end, 10);
            if (*end || high < low || high - low >= SHUF_ITEMS) { return usage(); }
            count = (unsigned)(high - low + 1);
            range = true;
        } else {
            return usage();
        }
    }
    if (words) {
        for (; at < argc; ++at) {
            int64_t n = uos_arg(at, text + used, sizeof(text) - used > 512 ? 512 : sizeof(text) - used);
            if (n < 0) { return usage(); }
            start[count] = (uint32_t)used;
            length[count++] = (uint32_t)n;
            used += (size_t)n;
        }
    } else if (!range) {
        if (argc - at > 1) { return usage(); }
        struct text_reader reader = {.input = text_open_input(at < argc ? at : 0)};
        if (reader.input < 0) {
            uos_puts("shuf: cannot open input\n");
            return 1;
        }
        unsigned char line[TEXT_LINE_BYTES];
        size_t bytes;
        bool newline;
        int status;
        while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
            if (count == SHUF_ITEMS || bytes > sizeof(text) - used) {
                uos_puts("shuf: input too large\n");
                return file_input_finish(reader.input, 1);
            }
            memcpy(text + used, line, bytes);
            start[count] = (uint32_t)used;
            length[count++] = (uint32_t)bytes;
            used += bytes;
        }
        (void)file_input_finish(reader.input, 0);
        if (status < 0) { return 1; }
    }
    if (!seeded && uos_random(&seed, sizeof(seed))) {
        uos_puts("shuf: no random source\n");
        return 1;
    }
    struct sh_random random;
    sh_seed(&random, seed);
    for (unsigned i = 0; i < count; ++i) { order[i] = i; }
    sh_shuffle(&random, order, count);
    for (unsigned i = 0; i < count && i < limit; ++i) {
        bool ok;
        if (range) {
            char number[24];
            size_t n = sizeof(number);
            number[--n] = '\n';
            uint64_t v = low + order[i];
            do {
                number[--n] = (char)('0' + v % 10);
                v /= 10;
            } while (v);
            ok = text_write(number + n, sizeof(number) - n);
        } else {
            ok = text_write(text + start[order[i]], length[order[i]]) && text_write("\n", 1);
        }
        if (!ok) { return 1; }
    }
    return 0;
}
