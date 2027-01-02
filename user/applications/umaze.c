/* umaze [-a dfs|prim] [-s SEED] [-p] [WxH] | umaze -r [FILE] (task 690):
 * prints a perfect maze of W x H cells (10 x 10 by default, at most
 * 128 x 128), made by the recursive backtracker (dfs) or Prim's algorithm
 * from SEED (a random one by default, printed). -p marks the shortest path
 * from the top-left cell to the bottom-right one. -r reads a maze and
 * marks that path. */
#include "libc.h"
#include "maze.h"
#include "text_io.h"

static struct mz_maze maze;
static uint32_t path[MZ_CELLS];
static char text[(2 * MZ_MAX + 3) * (2 * MZ_MAX + 1) + 1];

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

static int solve_and_print(void)
{
    unsigned length = mz_solve(&maze, 0, maze.width * maze.height - 1, path);
    if (!mz_render(&maze, path, length, write_out, NULL)) { return 1; }
    if (!length) {
        uos_puts("umaze: no path\n");
        return 1;
    }
    printf("path %u cells\n", length);
    return 0;
}

static int read_maze(unsigned arg)
{
    int64_t input = text_open_input(arg);
    if (input < 0) {
        uos_puts("umaze: cannot open input\n");
        return 1;
    }
    size_t used = 0;
    int64_t n = 0;
    while (used < sizeof(text) &&
           (n = file_input_read(
                input, text + used, sizeof(text) - used < TEXT_IO_BYTES ? sizeof(text) - used : TEXT_IO_BYTES)) > 0) {
        used += (size_t)n;
    }
    if (file_input_finish(input, n < 0 ? 1 : 0)) {
        uos_puts("umaze: read failed\n");
        return 1;
    }
    if (used == sizeof(text) || !mz_parse(&maze, text, used)) {
        uos_puts("umaze: not a maze of '#', ' ' and '.' with odd sides of at most 257\n");
        return 1;
    }
    return solve_and_print();
}

static bool size(const char *arg, unsigned *width, unsigned *height)
{
    char *end;
    unsigned long w = strtoul(arg, &end, 10);
    if (end == arg || (*end != 'x' && *end != 'X')) { return false; }
    const char *rest = end + 1;
    unsigned long h = strtoul(rest, &end, 10);
    if (end == rest || *end || !w || !h || w > MZ_MAX || h > MZ_MAX) { return false; }
    *width = (unsigned)w;
    *height = (unsigned)h;
    return true;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char arg[64];
    unsigned width = 10, height = 10;
    enum mz_algorithm algorithm = MZ_BACKTRACKER;
    bool show_path = false, seeded = false;
    uint64_t seed = 0;
    if (argc > 1 && uos_arg(1, arg, sizeof(arg)) > 0 && !strcmp(arg, "-r")) {
        if (argc > 3) { goto usage; }
        return read_maze(argc == 3 ? 2 : 0);
    }
    for (unsigned at = 1; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0) { goto usage; }
        if (!strcmp(arg, "-p")) {
            show_path = true;
        } else if (!strcmp(arg, "-a") && at + 1 < argc) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0) { goto usage; }
            if (!strcmp(arg, "dfs")) {
                algorithm = MZ_BACKTRACKER;
            } else if (!strcmp(arg, "prim")) {
                algorithm = MZ_PRIM;
            } else {
                goto usage;
            }
        } else if (!strcmp(arg, "-s") && at + 1 < argc) {
            char *end;
            if (uos_arg(++at, arg, sizeof(arg)) <= 0) { goto usage; }
            seed = strtoull(arg, &end, 10);
            if (end == arg || *end || arg[0] == '-') { goto usage; }
            seeded = true;
        } else if (arg[0] != '-' && size(arg, &width, &height)) {
            continue;
        } else {
            goto usage;
        }
    }
    if (!seeded) {
        if (uos_random(&seed, sizeof(seed))) {
            uos_puts("umaze: no random seed\n");
            return 1;
        }
        seed %= 1000000000;
        printf("seed %llu\n", (unsigned long long)seed);
    }
    if (!mz_generate(&maze, width, height, algorithm, seed)) { goto usage; }
    if (show_path) { return solve_and_print(); }
    return mz_render(&maze, NULL, 0, write_out, NULL) ? 0 : 1;
usage:
    uos_puts("Usage: umaze [-a dfs|prim] [-s SEED] [-p] [WxH] | umaze -r [FILE]\n");
    return 2;
}
