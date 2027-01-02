/* usudoku [-c] [-p] [FILE] (task 702): solves each Sudoku puzzle of FILE or
 * standard input and says whether its solution is unique. A puzzle is 81
 * cells on one line or several: 1-9 are digits, 0 '.' and '_' empty cells,
 * blanks, '|', '-' and '+' are ignored, and '#' starts a comment. Solutions
 * (a line, or a grid with -p) are followed by "# unique" or "# not unique",
 * so the output reads back as puzzles. With -c each grid is checked
 * instead: "valid" for a complete grid without repeated digits.
 * Exit status: 0 when every puzzle has exactly one solution (with -c, every
 * grid is valid), 1 otherwise, 2 for bad input or usage. */
#include "libc.h"
#include "sudoku.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static const char *unit_name(char kind) { return kind == 'r' ? "row" : kind == 'c' ? "column" : "box"; }

static struct sdk_solver solver;

/* Returns 0 for a puzzle with one solution (or a valid grid), 1 otherwise. */
static int handle(const uint8_t puzzle[SDK_CELLS], bool checking, bool pretty)
{
    struct sdk_conflict conflict;
    bool conflicting = sdk_conflicts(puzzle, &conflict);
    if (conflicting) {
        printf(
            "%s: %s %u has two %us\n", checking ? "invalid" : "# no solution", unit_name(conflict.kind), conflict.index,
            conflict.digit);
        return 1;
    }
    if (checking) {
        unsigned empty = SDK_CELLS - sdk_filled(puzzle);
        if (empty) {
            printf("incomplete: %u empty cell%s\n", empty, empty == 1 ? "" : "s");
            return 1;
        }
        puts("valid");
        return 0;
    }
    uint8_t solution[SDK_CELLS];
    unsigned count = sdk_solve(&solver, puzzle, 2, solution);
    if (!count) {
        puts("# no solution");
        return 1;
    }
    if (!sdk_format(solution, pretty, write_out, NULL)) { return 1; }
    puts(count == 1 ? "# unique" : "# not unique");
    return count == 1 ? 0 : 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    bool checking = false, pretty = false;
    char arg[8];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-c")) {
            checking = true;
        } else if (!strcmp(arg, "-p")) {
            pretty = true;
        } else {
            uos_puts("Usage: usudoku [-c] [-p] [FILE]\n");
            return 2;
        }
    }
    if (at + 1 < argc) {
        uos_puts("Usage: usudoku [-c] [-p] [FILE]\n");
        return 2;
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("usudoku: cannot open input\n");
        return 2;
    }
    struct sdk_reader reader;
    sdk_reader_init(&reader);
    uint8_t puzzle[SDK_CELLS];
    char chunk[TEXT_IO_BYTES];
    unsigned puzzles = 0;
    int status = 0;
    int64_t n;
    while ((n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        for (size_t done = 0, used; done < (size_t)n; done += used) {
            int r = sdk_read(&reader, chunk + done, (size_t)n - done, &used, puzzle);
            if (r < 0) {
                unsigned char bad = (unsigned char)chunk[done + used];
                printf("usudoku: line %u: unexpected character 0x%02x\n", reader.line, bad);
                return file_input_finish(input, 2);
            }
            if (r > 0) {
                ++puzzles;
                if (handle(puzzle, checking, pretty)) { status = 1; }
            }
        }
    }
    if (n < 0) {
        uos_puts("usudoku: read failed\n");
        return file_input_finish(input, 2);
    }
    if (sdk_reader_pending(&reader) || !puzzles) {
        uos_puts(sdk_reader_pending(&reader) ? "usudoku: incomplete puzzle at the end\n" : "usudoku: no puzzle\n");
        return file_input_finish(input, 2);
    }
    return file_input_finish(input, status);
}
