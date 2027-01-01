/* ulife [-r RULE] [-g GENERATIONS] [-s WIDTHxHEIGHT] [-b] [FILE] (task 671):
 * runs an RLE pattern (from FILE or standard input) for some generations on
 * a torus (or a bounded board with -b) and prints the board. */
#include "libc.h"
#include "life.h"
#include "text_io.h"

static struct life board;

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, generations = 0, width = 32, height = 16;
    bool wrap = true;
    char arg[32], rule[32] = "";
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        bool ok = true;
        if (!strcmp(arg, "-b")) {
            wrap = false;
        } else if (!strcmp(arg, "-r") && at + 1 < argc) {
            ok = uos_arg(++at, rule, sizeof(rule)) > 0;
        } else if (!strcmp(arg, "-g") && at + 1 < argc) {
            ok = uos_arg(++at, arg, sizeof(arg)) > 0 && app_args_uint(arg, 1000000, &generations);
        } else if (!strcmp(arg, "-s") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            char *end;
            width = (unsigned)strtoul(arg, &end, 10);
            ok = *end == 'x';
            if (ok) { height = (unsigned)strtoul(end + 1, &end, 10); }
            ok = ok && !*end && width && height && width <= LIFE_MAX && height <= LIFE_MAX;
        } else {
            ok = false;
        }
        if (!ok) {
            uos_puts("Usage: ulife [-r RULE] [-g GENERATIONS] [-s WIDTHxHEIGHT] [-b] [FILE]\n");
            return 2;
        }
    }
    life_init(&board, width, height, wrap);
    static char text[16384];
    size_t used = 0;
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("ulife: cannot open input\n");
        return 1;
    }
    for (int64_t n; used < sizeof(text) &&
         (n = file_input_read(
              input, text + used, sizeof(text) - used > TEXT_IO_BYTES ? TEXT_IO_BYTES : sizeof(text) - used)) > 0;) {
        used += (size_t)n;
    }
    (void)file_input_finish(input, 0);
    if (!life_load_rle(&board, text, used, 0, 0)) {
        uos_puts("ulife: bad RLE pattern or pattern larger than the board\n");
        return 1;
    }
    if (rule[0] && !life_rule(&board, rule)) {
        uos_puts("ulife: bad rule (use the form B3/S23)\n");
        return 2;
    }
    for (unsigned g = 0; g < generations; ++g) { life_step(&board); }
    static char row[LIFE_MAX + 1];
    for (unsigned y = 0; y < board.height; ++y) {
        for (unsigned x = 0; x < board.width; ++x) { row[x] = life_get(&board, x, y) ? 'O' : '.'; }
        row[board.width] = '\n';
        if (!text_write(row, board.width + 1)) { return 1; }
    }
    printf("generation %u population %u\n", generations, life_population(&board));
    return 0;
}
