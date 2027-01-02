/* umaze engine (task 690); see maze.h. Uses shuffle.c for random numbers. */
#include "maze.h"
#include "shuffle.h"

/* Work space shared by generation, solving and rendering. */
static uint32_t queue[MZ_CELLS], previous[MZ_CELLS];
static unsigned char mark[MZ_CELLS];

static unsigned cells(const struct mz_maze *m) { return m->width * m->height; }

/* Up to four neighbours of cell c. */
static unsigned neighbours(const struct mz_maze *m, unsigned c, uint32_t out[4])
{
    unsigned x = c % m->width, y = c / m->width, n = 0;
    if (y) { out[n++] = c - m->width; }
    if (x + 1 < m->width) { out[n++] = c + 1; }
    if (y + 1 < m->height) { out[n++] = c + m->width; }
    if (x) { out[n++] = c - 1; }
    return n;
}

static void carve(struct mz_maze *m, unsigned a, unsigned b)
{
    unsigned low = a < b ? a : b, high = a < b ? b : a;
    m->open[low] |= high == low + m->width ? MZ_SOUTH : MZ_EAST;
}

bool mz_passage(const struct mz_maze *m, unsigned a, unsigned b)
{
    unsigned n = cells(m);
    if (a >= n || b >= n) { return false; }
    unsigned low = a < b ? a : b, high = a < b ? b : a;
    if (high == low + 1 && low % m->width + 1 < m->width) { return m->open[low] & MZ_EAST; }
    if (high == low + m->width) { return m->open[low] & MZ_SOUTH; }
    return false;
}

static void backtracker(struct mz_maze *m, struct sh_random *r)
{
    unsigned depth = 0;
    queue[depth++] = (uint32_t)sh_below(r, cells(m));
    mark[queue[0]] = 1;
    while (depth) {
        uint32_t c = queue[depth - 1], around[4], fresh[4];
        unsigned n = neighbours(m, c, around), k = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (!mark[around[i]]) { fresh[k++] = around[i]; }
        }
        if (!k) {
            --depth;
            continue;
        }
        uint32_t next = fresh[sh_below(r, k)];
        carve(m, c, next);
        mark[next] = 1;
        queue[depth++] = next;
    }
}

/* mark: 1 in the maze, 2 on the frontier. */
static void prim(struct mz_maze *m, struct sh_random *r)
{
    unsigned frontier = 0;
    uint32_t start = (uint32_t)sh_below(r, cells(m)), around[4];
    mark[start] = 1;
    unsigned n = neighbours(m, start, around);
    for (unsigned i = 0; i < n; ++i) {
        mark[around[i]] = 2;
        queue[frontier++] = around[i];
    }
    while (frontier) {
        unsigned pick = (unsigned)sh_below(r, frontier);
        uint32_t c = queue[pick], inside[4] = {0};
        queue[pick] = queue[--frontier];
        n = neighbours(m, c, around);
        unsigned k = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (mark[around[i]] == 1) { inside[k++] = around[i]; }
        }
        /* A frontier cell always touches the maze. */
        if (k) { carve(m, c, inside[sh_below(r, k)]); }
        mark[c] = 1;
        for (unsigned i = 0; i < n; ++i) {
            if (!mark[around[i]]) {
                mark[around[i]] = 2;
                queue[frontier++] = around[i];
            }
        }
    }
}

bool mz_generate(struct mz_maze *m, unsigned width, unsigned height, enum mz_algorithm algorithm, uint64_t seed)
{
    if (!width || !height || width > MZ_MAX || height > MZ_MAX) { return false; }
    m->width = width;
    m->height = height;
    for (unsigned i = 0; i < width * height; ++i) { m->open[i] = mark[i] = 0; }
    struct sh_random r;
    sh_seed(&r, seed);
    if (algorithm == MZ_PRIM) {
        prim(m, &r);
    } else {
        backtracker(m, &r);
    }
    return true;
}

static unsigned degree(const struct mz_maze *m, unsigned c)
{
    uint32_t around[4];
    unsigned n = neighbours(m, c, around), d = 0;
    for (unsigned i = 0; i < n; ++i) { d += mz_passage(m, c, around[i]); }
    return d;
}

unsigned mz_passages(const struct mz_maze *m)
{
    unsigned total = 0;
    for (unsigned c = 0; c < cells(m); ++c) { total += degree(m, c); }
    return total / 2;
}

unsigned mz_dead_ends(const struct mz_maze *m)
{
    unsigned total = 0;
    for (unsigned c = 0; c < cells(m); ++c) { total += degree(m, c) == 1; }
    return total;
}

/* Breadth-first search from start; previous[] leads back to it. Returns
 * the cells reached. */
static unsigned search(const struct mz_maze *m, unsigned start, unsigned goal)
{
    unsigned head = 0, tail = 0, n = cells(m);
    for (unsigned i = 0; i < n; ++i) { mark[i] = 0; }
    mark[start] = 1;
    previous[start] = start;
    queue[tail++] = start;
    while (head < tail) {
        uint32_t c = queue[head++], around[4];
        if (c == goal) { break; }
        unsigned k = neighbours(m, c, around);
        for (unsigned i = 0; i < k; ++i) {
            if (!mark[around[i]] && mz_passage(m, c, around[i])) {
                mark[around[i]] = 1;
                previous[around[i]] = c;
                queue[tail++] = around[i];
            }
        }
    }
    return tail;
}

bool mz_perfect(const struct mz_maze *m)
{
    unsigned n = cells(m);
    return n && mz_passages(m) == n - 1 && search(m, 0, n) == n;
}

unsigned mz_solve(const struct mz_maze *m, unsigned start, unsigned goal, uint32_t *path)
{
    unsigned n = cells(m);
    if (start >= n || goal >= n) { return 0; }
    (void)search(m, start, goal);
    if (!mark[goal]) { return 0; }
    unsigned length = 1;
    for (uint32_t c = goal; c != start; c = previous[c]) { ++length; }
    unsigned at = length;
    for (uint32_t c = goal;; c = previous[c]) {
        path[--at] = c;
        if (c == start) { break; }
    }
    return length;
}

bool mz_render(const struct mz_maze *m, const uint32_t *path, unsigned length, mz_write write, void *context)
{
    unsigned n = cells(m), columns = 2 * m->width + 1;
    for (unsigned i = 0; i < n; ++i) { mark[i] = 0; }
    /* mark bits: 1 on the path, 2 path goes east, 4 path goes south. */
    for (unsigned i = 0; i < length; ++i) {
        if (path[i] >= n) { return false; }
        mark[path[i]] |= 1;
        if (i + 1 < length && mz_passage(m, path[i], path[i + 1])) {
            unsigned a = path[i], b = path[i + 1], low = a < b ? a : b, high = a < b ? b : a;
            mark[low] |= high == low + m->width ? 4 : 2;
        }
    }
    char line[2 * MZ_MAX + 2];
    for (unsigned row = 0; row < 2 * m->height + 1; ++row) {
        for (unsigned x = 0; x < columns; ++x) { line[x] = '#'; }
        if (row % 2) {
            unsigned y = row / 2;
            for (unsigned x = 0; x < m->width; ++x) {
                unsigned c = y * m->width + x;
                line[2 * x + 1] = mark[c] & 1 ? '.' : ' ';
                if (x + 1 < m->width && m->open[c] & MZ_EAST) { line[2 * x + 2] = mark[c] & 2 ? '.' : ' '; }
            }
        } else if (row && row < 2 * m->height) {
            unsigned y = row / 2 - 1;
            for (unsigned x = 0; x < m->width; ++x) {
                unsigned c = y * m->width + x;
                if (m->open[c] & MZ_SOUTH) { line[2 * x + 1] = mark[c] & 4 ? '.' : ' '; }
            }
        }
        line[columns] = '\n';
        if (!write(context, line, columns + 1)) { return false; }
    }
    return true;
}

bool mz_parse(struct mz_maze *m, const char *text, size_t bytes)
{
    size_t columns = 0, rows = 0, at = 0;
    /* First pass: every line has the same odd length. */
    while (at < bytes) {
        size_t start = at;
        while (at < bytes && text[at] != '\n') { ++at; }
        size_t end = at;
        if (end > start && text[end - 1] == '\r') { --end; }
        at += at < bytes;
        if (end == start && at >= bytes) { break; }
        if (!rows) { columns = end - start; }
        if (end - start != columns) { return false; }
        ++rows;
    }
    if (columns < 3 || rows < 3 || !(columns & 1) || !(rows & 1) || columns > 2 * MZ_MAX + 1 || rows > 2 * MZ_MAX + 1) {
        return false;
    }
    m->width = (unsigned)(columns / 2);
    m->height = (unsigned)(rows / 2);
    for (unsigned i = 0; i < m->width * m->height; ++i) { m->open[i] = 0; }
    at = 0;
    for (size_t row = 0; row < rows; ++row) {
        const char *line = text + at;
        while (at < bytes && text[at] != '\n') { ++at; }
        ++at;
        for (size_t x = 0; x < columns; ++x) {
            char c = line[x];
            bool border = !row || row + 1 == rows || !x || x + 1 == columns, post = !(row & 1) && !(x & 1);
            bool cell = (row & 1) && (x & 1);
            if (c != '#' && c != ' ' && c != '.') { return false; }
            if ((border || post) && c != '#') { return false; }
            if (cell && c == '#') { return false; }
            if (border || post || cell || c == '#') { continue; }
            unsigned cx = (unsigned)(x / 2), cy = (unsigned)(row / 2);
            if (row & 1) {
                m->open[cy * m->width + cx - 1] |= MZ_EAST;
            } else {
                m->open[(cy - 1) * m->width + cx] |= MZ_SOUTH;
            }
        }
    }
    return true;
}
