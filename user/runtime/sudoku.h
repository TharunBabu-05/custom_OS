#ifndef OUROS_SUDOKU_H
#define OUROS_SUDOKU_H
/* usudoku (task 702): 9 x 9 Sudoku by constraint propagation (naked and
 * hidden singles) and backtracking on the most constrained choice: a cell
 * with the fewest candidates or a digit with the fewest places in a unit.
 * Independent of files so host tests can drive it. A grid is 81 cells in
 * row order, 0 for an empty cell and 1-9 for a digit. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SDK_CELLS = 81, SDK_DEPTH = SDK_CELLS + 1 };

typedef bool (*sdk_write)(void *context, const char *data, size_t bytes);

/* Puzzle text: 1-9 are digits; 0, '.' and '_' are empty cells; blanks, '|',
 * '-' and '+' are layout and ignored; '#' starts a comment to the end of
 * the line. 81 cells make a puzzle, on one line or on several. */
struct sdk_reader {
    uint8_t cell[SDK_CELLS];
    unsigned count, line;
    bool comment;
};
void sdk_reader_init(struct sdk_reader *);
/* Consumes text until a puzzle is complete: 1 with the puzzle in grid, 0
 * when the text ran out first, -1 for a character that is not puzzle text
 * (the reader's line says where). used is the number of bytes consumed. */
int sdk_read(struct sdk_reader *, const char *text, size_t bytes, size_t *used, uint8_t grid[SDK_CELLS]);
/* True when cells of an unfinished puzzle are pending (text ended early). */
bool sdk_reader_pending(const struct sdk_reader *);

/* A digit repeated in a unit. kind is 'r' (row), 'c' (column) or 'b' (box),
 * index is 1-9 (boxes count left to right, top to bottom). */
struct sdk_conflict {
    char kind;
    unsigned index, digit;
};
/* True when the grid's digits repeat in some unit; the first such is
 * described in conflict (may be NULL). Cells above 9 also count. */
bool sdk_conflicts(const uint8_t grid[SDK_CELLS], struct sdk_conflict *conflict);

struct sdk_state {
    uint8_t cell[SDK_CELLS];
    uint16_t row[9], column[9], box[9]; /* bit d-1: digit d is placed */
};
/* A choice: with digit 0, at is a cell and left the digits still to try
 * there; otherwise at is a unit (rows 0-8, columns 9-17, boxes 18-26) and
 * left the places (bit k: its k-th cell) still to try for digit. */
struct sdk_branch {
    uint8_t at, digit;
    uint16_t left;
};
struct sdk_solver {
    struct sdk_state level[SDK_DEPTH];
    struct sdk_branch branch[SDK_DEPTH];
    uint64_t guesses, nodes; /* statistics of the last solve */
};
/* Counts solutions up to limit (at least 1) and stores the first one found
 * in solution (may be NULL). 0 when there is none, including for
 * conflicting digits; limit 2 tells whether a solution is unique. */
unsigned sdk_solve(struct sdk_solver *, const uint8_t puzzle[SDK_CELLS], unsigned limit, uint8_t solution[SDK_CELLS]);
/* True when candidate is a complete grid without conflicts that keeps every
 * digit of puzzle. */
bool sdk_check(const uint8_t puzzle[SDK_CELLS], const uint8_t candidate[SDK_CELLS]);
unsigned sdk_filled(const uint8_t grid[SDK_CELLS]);

/* One line of 81 characters ('.' for empty cells), or with pretty a 9-line
 * grid with '|' between boxes and a rule between bands. */
bool sdk_format(const uint8_t grid[SDK_CELLS], bool pretty, sdk_write, void *context);
#endif
