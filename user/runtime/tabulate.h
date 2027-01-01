#ifndef OUROS_TABULATE_H
#define OUROS_TABULATE_H
/* Engines of column and tsort (task 666). */
#include <stdbool.h>
#include <stddef.h>

enum { TB_BYTES = 65536, TB_LINES = 4096, TB_COLUMNS = 64, TB_NODES = 2048, TB_EDGES = 8192 };

typedef bool (*tb_write)(void *context, const char *data, size_t bytes);

/* column keeps the whole input. */
struct tb_table {
    char text[TB_BYTES];
    size_t used;
    unsigned lines, start[TB_LINES], length[TB_LINES];
};
bool tb_add_line(struct tb_table *, const char *line, size_t bytes);
/* -t: fields split on any of separators (blanks when NULL; empty fields
 * from runs are dropped), padded to each column's widest field, joined by
 * output (two spaces when NULL); the last column is not padded. */
bool tb_table(const struct tb_table *, const char *separators, const char *output, tb_write, void *context);
/* Fill mode (BSD column): entries padded with tabs to the widest entry
 * rounded up to a tab stop, down the columns, or across with rows_first. */
bool tb_fill(const struct tb_table *, unsigned width, bool rows_first, tb_write, void *context);

/* tsort: pairs "a b" mean a comes before b; "a a" names a node alone. */
struct tb_graph {
    char names[TB_BYTES];
    size_t used;
    unsigned nodes, name_start[TB_NODES], name_length[TB_NODES], indegree[TB_NODES], first_edge[TB_NODES];
    unsigned edges, edge_to[TB_EDGES], edge_next[TB_EDGES];
    bool done[TB_NODES];
};
void tb_graph_init(struct tb_graph *);
bool tb_graph_pair(struct tb_graph *, const char *a, size_t a_bytes, const char *b, size_t b_bytes);
/* Writes a topological order: ready nodes in the order they first
 * appeared. A loop is reported on diagnostics, broken at its first node,
 * and makes the result 1; 2 means a write failed. */
int tb_tsort(struct tb_graph *, tb_write out, tb_write diagnostics, void *context);
#endif
