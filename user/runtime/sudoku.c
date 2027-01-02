/* usudoku (task 702); see sudoku.h. Each search level holds a whole grid
 * with the digit masks of its rows, columns and boxes. Propagation places
 * naked singles (a cell with one candidate) and hidden singles (a digit with
 * one place in a unit) until nothing changes, and fails when a cell has no
 * candidate or a unit has no place for a missing digit. Search then branches
 * on the most constrained choice, a cell or a digit of a unit, as an exact
 * cover solver would. Every level places at least one digit, so 82 levels
 * are enough and no recursion is needed. */
#include "sudoku.h"

static unsigned box_of(unsigned cell) { return cell / 27 * 3 + cell % 9 / 3; }

/* The k-th cell (0-8) of unit u: rows 0-8, columns 9-17, boxes 18-26. */
static unsigned unit_cell(unsigned u, unsigned k)
{
    if (u < 9) { return u * 9 + k; }
    if (u < 18) { return k * 9 + (u - 9); }
    u -= 18;
    return (u / 3 * 3 + k / 3) * 9 + u % 3 * 3 + k % 3;
}

static unsigned bits(unsigned mask)
{
    unsigned n = 0;
    for (; mask; mask &= mask - 1) { ++n; }
    return n;
}

static unsigned digit_of(unsigned bit)
{
    unsigned d = 1;
    while (!(bit & 1)) {
        bit >>= 1;
        ++d;
    }
    return d;
}

static uint16_t candidates(const struct sdk_state *s, unsigned cell)
{ return (uint16_t)(~(s->row[cell / 9] | s->column[cell % 9] | s->box[box_of(cell)]) & 0x1ff); }

static bool place(struct sdk_state *s, unsigned cell, unsigned digit)
{
    uint16_t bit = (uint16_t)(1u << (digit - 1));
    unsigned r = cell / 9, c = cell % 9, b = box_of(cell);
    if (s->cell[cell] || ((s->row[r] | s->column[c] | s->box[b]) & bit)) { return false; }
    s->cell[cell] = (uint8_t)digit;
    s->row[r] |= bit;
    s->column[c] |= bit;
    s->box[b] |= bit;
    return true;
}

/* Naked and hidden singles to a fixed point; false on a contradiction. */
static bool propagate(struct sdk_state *s)
{
    for (bool changed = true; changed;) {
        changed = false;
        for (unsigned cell = 0; cell < SDK_CELLS; ++cell) {
            if (s->cell[cell]) { continue; }
            unsigned m = candidates(s, cell);
            if (!m) { return false; }
            if (!(m & (m - 1))) {
                (void)place(s, cell, digit_of(m));
                changed = true;
            }
        }
        for (unsigned u = 0; u < 27; ++u) {
            unsigned once = 0, twice = 0, placed = 0;
            for (unsigned k = 0; k < 9; ++k) {
                unsigned cell = unit_cell(u, k);
                if (s->cell[cell]) {
                    placed |= 1u << (s->cell[cell] - 1);
                    continue;
                }
                unsigned m = candidates(s, cell);
                twice |= once & m;
                once |= m;
            }
            unsigned missing = ~placed & 0x1ff;
            if (missing & ~once) { return false; }
            for (unsigned single = once & ~twice & missing; single; single &= single - 1) {
                unsigned bit = single & (0u - single), k = 0;
                while (k < 9 && (s->cell[unit_cell(u, k)] || !(candidates(s, unit_cell(u, k)) & bit))) { ++k; }
                /* One cell that is the only place for two digits. */
                if (k == 9 || !place(s, unit_cell(u, k), digit_of(bit))) { return false; }
                changed = true;
            }
        }
    }
    return true;
}

/* The most constrained choice: an empty cell with the fewest candidates,
 * or a missing digit with the fewest places in a unit. False when the grid
 * is full. After propagation every choice has at least two options. */
static bool choose(const struct sdk_state *s, struct sdk_branch *branch)
{
    unsigned fewest = 10;
    for (unsigned cell = 0; cell < SDK_CELLS; ++cell) {
        if (s->cell[cell]) { continue; }
        unsigned m = candidates(s, cell), n = bits(m);
        if (n < fewest) {
            fewest = n;
            *branch = (struct sdk_branch){(uint8_t)cell, 0, (uint16_t)m};
        }
    }
    if (fewest == 10) { return false; }
    if (fewest <= 2) { return true; }
    for (unsigned u = 0; u < 27; ++u) {
        uint16_t places[9] = {0};
        unsigned placed = 0;
        for (unsigned k = 0; k < 9; ++k) {
            unsigned cell = unit_cell(u, k);
            if (s->cell[cell]) {
                placed |= 1u << (s->cell[cell] - 1);
                continue;
            }
            for (unsigned m = candidates(s, cell); m; m &= m - 1) {
                places[digit_of(m & (0u - m)) - 1] |= (uint16_t)(1u << k);
            }
        }
        for (unsigned d = 0; d < 9; ++d) {
            unsigned n = bits(places[d]);
            if (!(placed & (1u << d)) && n < fewest) {
                fewest = n;
                *branch = (struct sdk_branch){(uint8_t)u, (uint8_t)(d + 1), places[d]};
                if (n <= 2) { return true; }
            }
        }
    }
    return true;
}

/* Applies one option of a branch to a copy of the level it was taken on. */
static bool take(struct sdk_state *s, const struct sdk_branch *branch, unsigned bit)
{
    if (!branch->digit) { return place(s, branch->at, digit_of(bit)); }
    return place(s, unit_cell(branch->at, digit_of(bit) - 1), branch->digit);
}

unsigned
sdk_solve(struct sdk_solver *solver, const uint8_t puzzle[SDK_CELLS], unsigned limit, uint8_t solution[SDK_CELLS])
{
    if (!limit) { limit = 1; }
    solver->guesses = solver->nodes = 0;
    struct sdk_state *root = &solver->level[0];
    *root = (struct sdk_state){0};
    for (unsigned cell = 0; cell < SDK_CELLS; ++cell) {
        if (puzzle[cell] > 9 || (puzzle[cell] && !place(root, cell, puzzle[cell]))) { return 0; }
    }
    if (!propagate(root)) { return 0; }
    unsigned depth = 0, found = 0;
    for (;;) {
        ++solver->nodes;
        if (!choose(&solver->level[depth], &solver->branch[depth])) {
            if (!found++ && solution) {
                for (unsigned i = 0; i < SDK_CELLS; ++i) { solution[i] = solver->level[depth].cell[i]; }
            }
            if (found == limit || !depth) { return found; }
            --depth; /* resume the branch that led here */
        }
        for (;;) {
            struct sdk_branch *branch = &solver->branch[depth];
            unsigned left = branch->left;
            if (!left) {
                if (!depth) { return found; }
                --depth;
                continue;
            }
            unsigned bit = left & (0u - left);
            branch->left = (uint16_t)(left & ~bit);
            ++solver->guesses;
            struct sdk_state *next = &solver->level[depth + 1];
            *next = solver->level[depth];
            if (take(next, branch, bit) && propagate(next)) {
                ++depth;
                break;
            }
        }
    }
}

bool sdk_conflicts(const uint8_t grid[SDK_CELLS], struct sdk_conflict *conflict)
{
    static const char kinds[3] = {'r', 'c', 'b'};
    for (unsigned u = 0; u < 27; ++u) {
        unsigned seen = 0;
        for (unsigned k = 0; k < 9; ++k) {
            unsigned d = grid[unit_cell(u, k)];
            if (!d) { continue; }
            if (d > 9 || (seen & (1u << (d - 1)))) {
                if (conflict) { *conflict = (struct sdk_conflict){kinds[u / 9], u % 9 + 1, d}; }
                return true;
            }
            seen |= 1u << (d - 1);
        }
    }
    return false;
}

bool sdk_check(const uint8_t puzzle[SDK_CELLS], const uint8_t candidate[SDK_CELLS])
{
    for (unsigned i = 0; i < SDK_CELLS; ++i) {
        if (!candidate[i] || candidate[i] > 9 || (puzzle[i] && puzzle[i] != candidate[i])) { return false; }
    }
    return !sdk_conflicts(candidate, NULL);
}

unsigned sdk_filled(const uint8_t grid[SDK_CELLS])
{
    unsigned n = 0;
    for (unsigned i = 0; i < SDK_CELLS; ++i) { n += grid[i] != 0; }
    return n;
}

void sdk_reader_init(struct sdk_reader *r) { *r = (struct sdk_reader){.line = 1}; }

bool sdk_reader_pending(const struct sdk_reader *r) { return r->count != 0; }

int sdk_read(struct sdk_reader *r, const char *text, size_t bytes, size_t *used, uint8_t grid[SDK_CELLS])
{
    for (size_t i = 0; i < bytes; ++i) {
        char ch = text[i];
        if (ch == '\n') {
            ++r->line;
            r->comment = false;
            continue;
        }
        if (r->comment) { continue; }
        uint8_t value;
        if (ch >= '1' && ch <= '9') {
            value = (uint8_t)(ch - '0');
        } else if (ch == '0' || ch == '.' || ch == '_') {
            value = 0;
        } else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '|' || ch == '-' || ch == '+') {
            continue;
        } else if (ch == '#') {
            r->comment = true;
            continue;
        } else {
            *used = i;
            return -1;
        }
        r->cell[r->count++] = value;
        if (r->count == SDK_CELLS) {
            for (unsigned k = 0; k < SDK_CELLS; ++k) { grid[k] = r->cell[k]; }
            r->count = 0;
            *used = i + 1;
            return 1;
        }
    }
    *used = bytes;
    return 0;
}

bool sdk_format(const uint8_t grid[SDK_CELLS], bool pretty, sdk_write write, void *context)
{
    char line[24];
    if (!pretty) {
        char all[SDK_CELLS + 1];
        for (unsigned i = 0; i < SDK_CELLS; ++i) { all[i] = grid[i] && grid[i] <= 9 ? (char)('0' + grid[i]) : '.'; }
        all[SDK_CELLS] = '\n';
        return write(context, all, sizeof(all));
    }
    for (unsigned r = 0; r < 9; ++r) {
        if (r == 3 || r == 6) {
            if (!write(context, "------+-------+------\n", 22)) { return false; }
        }
        size_t n = 0;
        for (unsigned c = 0; c < 9; ++c) {
            if (c == 3 || c == 6) {
                line[n++] = '|';
                line[n++] = ' ';
            }
            unsigned d = grid[r * 9 + c];
            line[n++] = d && d <= 9 ? (char)('0' + d) : '.';
            line[n++] = c == 8 ? '\n' : ' ';
        }
        if (!write(context, line, n)) { return false; }
    }
    return true;
}
