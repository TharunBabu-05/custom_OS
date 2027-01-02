/* umaze (task 690): every generated maze is perfect by the test's own
 * union-find over the passage bits, the solver's path is valid and as
 * short as the test's own breadth-first search, the two algorithms have
 * their known dead-end rates (about 10% and 36%), and the text form is
 * exact and reads back. */
#include "maze.h"
#include <stdio.h>
#include <string.h>

static char output[1 << 17];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

static unsigned failed, total;
static void expect(bool ok, const char *name)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static unsigned parent[MZ_CELLS];
static unsigned find(unsigned x)
{
    while (parent[x] != x) { x = parent[x] = parent[parent[x]]; }
    return x;
}

/* A spanning tree: cells - 1 passages, none of them closing a cycle. */
static bool tree(const struct mz_maze *m)
{
    unsigned n = m->width * m->height, edges = 0;
    for (unsigned i = 0; i < n; ++i) { parent[i] = i; }
    for (unsigned c = 0; c < n; ++c) {
        unsigned x = c % m->width, y = c / m->width;
        for (int d = 0; d < 2; ++d) {
            unsigned bit = d ? MZ_SOUTH : MZ_EAST;
            if (!(m->open[c] & bit)) { continue; }
            if ((d == 0 && x + 1 >= m->width) || (d == 1 && y + 1 >= m->height)) { return false; }
            unsigned a = find(c), b = find(d ? c + m->width : c + 1);
            if (a == b) { return false; }
            parent[a] = b;
            ++edges;
        }
    }
    return edges == n - 1;
}

/* Distances from start by the test's own breadth-first search. */
static unsigned distance[MZ_CELLS], order[MZ_CELLS];
static bool linked(const struct mz_maze *m, unsigned a, unsigned b)
{
    unsigned low = a < b ? a : b, high = a < b ? b : a;
    if (high == low + m->width) { return m->open[low] & MZ_SOUTH; }
    return high == low + 1 && low / m->width == high / m->width && (m->open[low] & MZ_EAST);
}
static void distances(const struct mz_maze *m, unsigned start)
{
    unsigned n = m->width * m->height, head = 0, tail = 0;
    for (unsigned i = 0; i < n; ++i) { distance[i] = ~0u; }
    distance[start] = 0;
    order[tail++] = start;
    while (head < tail) {
        unsigned c = order[head++];
        unsigned next[4] = {c + 1, c - 1, c + m->width, c - m->width};
        for (int k = 0; k < 4; ++k) {
            if (next[k] < n && distance[next[k]] == ~0u && linked(m, c, next[k])) {
                distance[next[k]] = distance[c] + 1;
                order[tail++] = next[k];
            }
        }
    }
}

static bool valid_path(const struct mz_maze *m, const uint32_t *path, unsigned length, unsigned start, unsigned goal)
{
    distances(m, start);
    if (!length || path[0] != start || path[length - 1] != goal || distance[goal] + 1 != length) { return false; }
    for (unsigned i = 0; i + 1 < length; ++i) {
        if (!linked(m, path[i], path[i + 1])) { return false; }
    }
    return true;
}

static struct mz_maze a, b;
static uint32_t path[MZ_CELLS];

static void check_generation(void)
{
    static const unsigned sizes[][2] = {{1, 1}, {2, 1}, {1, 5}, {2, 2}, {5, 3}, {16, 16}, {31, 17}, {128, 128}};
    bool perfect = true, solved = true, round_trip = true;
    unsigned mazes = 0;
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        for (int algorithm = 0; algorithm < 2; ++algorithm) {
            for (uint64_t seed = 1; seed <= (sizes[s][0] == 128 ? 3 : 20); ++seed) {
                unsigned w = sizes[s][0], h = sizes[s][1], n = w * h;
                if (!mz_generate(&a, w, h, (enum mz_algorithm)algorithm, seed)) {
                    perfect = false;
                    continue;
                }
                ++mazes;
                perfect &= tree(&a) && mz_perfect(&a) && mz_passages(&a) == n - 1;
                unsigned goal = n - 1, start = (unsigned)(seed * 7919 % n);
                unsigned length = mz_solve(&a, 0, goal, path);
                solved &= valid_path(&a, path, length, 0, goal);
                length = mz_solve(&a, start, goal / 2, path);
                solved &= valid_path(&a, path, length, start, goal / 2);
                used = 0;
                round_trip &= mz_render(&a, path, length, collect, NULL) && mz_parse(&b, output, used) &&
                    b.width == w && b.height == h && !memcmp(a.open, b.open, n);
            }
        }
    }
    printf("%u mazes generated\n", mazes);
    expect(perfect, "every maze is perfect");
    expect(solved, "shortest paths");
    expect(round_trip, "text round trip");
    /* The same seed gives the same maze; another seed another one. */
    mz_generate(&a, 16, 16, MZ_PRIM, 5);
    mz_generate(&b, 16, 16, MZ_PRIM, 5);
    bool same = !memcmp(a.open, b.open, 256);
    mz_generate(&b, 16, 16, MZ_PRIM, 6);
    expect(same && memcmp(a.open, b.open, 256), "seeded");
    mz_generate(&b, 16, 16, MZ_BACKTRACKER, 5);
    expect(memcmp(a.open, b.open, 256) != 0, "algorithms differ");
    expect(!mz_generate(&a, 0, 4, MZ_PRIM, 1) && !mz_generate(&a, 129, 4, MZ_PRIM, 1), "sizes refused");
}

/* Dead ends: about 10% for the recursive backtracker and about 36% for
 * Prim's algorithm (Jamis Buck, "Mazes for Programmers"). */
static void check_dead_ends(void)
{
    unsigned ends[2] = {0};
    for (int algorithm = 0; algorithm < 2; ++algorithm) {
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            mz_generate(&a, 32, 32, (enum mz_algorithm)algorithm, seed);
            ends[algorithm] += mz_dead_ends(&a);
        }
    }
    double backtracker = ends[0] / (20.0 * 1024), prim = ends[1] / (20.0 * 1024);
    printf("dead ends: backtracker %.3f, Prim %.3f\n", backtracker, prim);
    expect(backtracker > 0.05 && backtracker < 0.15 && prim > 0.30 && prim < 0.42, "dead-end rates");
}

static void check_text(void)
{
    /* 3 x 2: 0-1, 1-4, 2-5, 3-4, 4-5. */
    memset(&a, 0, sizeof(a));
    a.width = 3;
    a.height = 2;
    a.open[0] = MZ_EAST;
    a.open[1] = MZ_SOUTH;
    a.open[2] = MZ_SOUTH;
    a.open[3] = MZ_EAST;
    a.open[4] = MZ_EAST;
    used = 0;
    expect(
        mz_render(&a, NULL, 0, collect, NULL) && !strcmp(output, "#######\n#   # #\n### # #\n#     #\n#######\n"),
        "render");
    unsigned length = mz_solve(&a, 0, 5, path);
    used = 0;
    expect(
        length == 4 && mz_render(&a, path, length, collect, NULL) &&
            !strcmp(output, "#######\n#...# #\n###.# #\n#  ...#\n#######\n"),
        "render a path");
    /* A read maze may have loops: the solver still finds the shortest path. */
    const char *loop = "#######\r\n#     #\r\n# ### #\r\n#     #\r\n#######";
    expect(
        mz_parse(&b, loop, strlen(loop)) && !mz_perfect(&b) && mz_passages(&b) == 6 && mz_solve(&b, 0, 5, path) == 4 &&
            valid_path(&b, path, 4, 0, 5),
        "loop");
    const char *walled = "#####\n# # #\n#####\n";
    expect(mz_parse(&b, walled, strlen(walled)) && !mz_solve(&b, 0, 1, path) && !mz_perfect(&b), "unreachable");
    static const char *const bad[] = {
        "",
        "###\n# #\n",
        "####\n#  #\n####\n",
        "###\n# #\n####\n",
        "###\n   \n###\n",
        "#####\n# x #\n#####\n",
        "#####\n#   #\n## ##\n#   #\n#####\n",
        "#####\n### #\n#####\n",
        "#####\n#   #\n# # #\n#   #\n# ###\n"};
    bool refused = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (mz_parse(&b, bad[i], strlen(bad[i]))) {
            printf("  accepted bad maze %zu\n", i);
            refused = false;
        }
    }
    expect(refused, "malformed text refused");
}

int main(void)
{
    check_generation();
    check_dead_ends();
    check_text();
    printf("%u of %u umaze cases passed\n", total - failed, total);
    return failed != 0;
}
