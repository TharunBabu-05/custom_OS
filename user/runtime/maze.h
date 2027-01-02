#ifndef OUROS_MAZE_H
#define OUROS_MAZE_H
/* umaze (task 690): seeded mazes on a grid of up to 128 x 128 cells, made
 * by the recursive backtracker (a depth-first search with an explicit
 * stack) or by randomized Prim's algorithm, with the random numbers of
 * shuffle.h. Both make perfect mazes: a spanning tree of the grid, so one
 * path joins any two cells. The solver is a breadth-first search, which
 * also finds shortest paths in read mazes that have loops.
 *
 * Text form: (2W+1) x (2H+1) characters, '#' for walls and posts, ' ' for
 * cells and openings, and '.' for a marked path. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { MZ_MAX = 128, MZ_CELLS = MZ_MAX * MZ_MAX };
enum { MZ_EAST = 1, MZ_SOUTH = 2 };
enum mz_algorithm { MZ_BACKTRACKER, MZ_PRIM };

typedef bool (*mz_write)(void *context, const char *data, size_t bytes);

/* Cell y * width + x; open[cell] has MZ_EAST and MZ_SOUTH for passages to
 * the cell to the east and to the south. */
struct mz_maze {
    unsigned width, height;
    unsigned char open[MZ_CELLS];
};

bool mz_generate(struct mz_maze *, unsigned width, unsigned height, enum mz_algorithm, uint64_t seed);
/* Whether two cells are neighbours with a passage between them. */
bool mz_passage(const struct mz_maze *, unsigned a, unsigned b);
unsigned mz_passages(const struct mz_maze *);
/* Connected, with exactly cells - 1 passages. */
bool mz_perfect(const struct mz_maze *);
/* Cells with one passage. */
unsigned mz_dead_ends(const struct mz_maze *);
/* The shortest path from start to goal into path (at most MZ_CELLS cells,
 * both ends included); its length, or 0 when goal is unreachable. */
unsigned mz_solve(const struct mz_maze *, unsigned start, unsigned goal, uint32_t *path);
/* Writes the text form, with the length cells of path marked. */
bool mz_render(const struct mz_maze *, const uint32_t *path, unsigned length, mz_write, void *context);
/* Reads the text form; any path marks are ignored. False when malformed. */
bool mz_parse(struct mz_maze *, const char *text, size_t bytes);
#endif
