#ifndef OUROS_GRAPH_H
#define OUROS_GRAPH_H
/* ugraph (task 703): graphs from edge lists, with Dijkstra shortest paths,
 * Kruskal minimum spanning forests, connected components and cycle
 * detection. Independent of files so host tests can drive it. Nodes are
 * numbered in the order their names first appear. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { GR_NODES = 1024, GR_EDGES = 4096, GR_NAME = 32, GR_SLOTS = 2048 };
#define GR_WEIGHT_MAX 1000000000000LL /* |weight| limit: sums of GR_EDGES weights fit int64 */
#define GR_UNREACHABLE INT64_MAX

struct gr_edge {
    uint32_t from, to;
    int64_t weight;
};
struct graph {
    bool directed, built;
    unsigned nodes, edges;
    struct gr_edge edge[GR_EDGES];
    char name[GR_NODES][GR_NAME];
    uint16_t slot[GR_SLOTS]; /* name hash: node + 1, 0 when free */
    uint32_t first[GR_NODES + 1], adjacent[2 * GR_EDGES]; /* edges at each node */
    uint32_t order[GR_EDGES], scratch[GR_EDGES]; /* for sorting */
    uint32_t parent[GR_NODES], via[GR_NODES], next[GR_NODES];
    uint8_t color[GR_NODES];
};

enum gr_error { GR_OK, GR_SYNTAX, GR_NAME_LONG, GR_NODES_FULL, GR_EDGES_FULL, GR_BAD_WEIGHT };
const char *gr_error_text(enum gr_error);

/* directed: path and cycle follow edge directions; spanning forests and
 * components always treat edges as undirected. */
void gr_init(struct graph *, bool directed);
/* The node with this name, added if new; -1 when the name is empty, longer
 * than GR_NAME - 1 bytes or the graph is full. */
int gr_node(struct graph *, const char *name, size_t bytes);
/* The node with this name, or -1. */
int gr_find(const struct graph *, const char *name, size_t bytes);
bool gr_add_edge(struct graph *, unsigned from, unsigned to, int64_t weight);
/* One line of an edge list: "FROM TO [WEIGHT]" (weight 1 when absent), or
 * a lone "NODE". Blanks separate words and '#' starts a comment. */
enum gr_error gr_parse_line(struct graph *, const char *line, size_t bytes);

/* Dijkstra from source: distance[n] is GR_UNREACHABLE when n cannot be
 * reached, and previous[n] the node before n on a shortest path (-1 for the
 * source and unreachable nodes). False when an edge weight is negative. */
bool gr_shortest(struct graph *, unsigned source, int64_t distance[GR_NODES], int32_t previous[GR_NODES]);
/* The path from the source to target found by gr_shortest, as nodes from
 * source to target; 0 when target is unreachable. */
unsigned gr_path(const int32_t previous[GR_NODES], unsigned source, unsigned target, uint32_t path[GR_NODES]);

/* Kruskal: a minimum spanning forest (a tree per component). chosen gets
 * its edge indices, in the order they were taken; returns the total weight. */
int64_t gr_spanning(struct graph *, uint32_t chosen[GR_NODES], unsigned *count, unsigned *trees);
/* component[n] numbers the components 0, 1, ... in the order of their first
 * node. Returns the number of components. */
unsigned gr_components(struct graph *, uint32_t component[GR_NODES]);
/* A cycle: edges[0..length) are edge indices in order around it and
 * nodes[0..length] its nodes (the first repeated at the end), so edge i
 * joins nodes i and i + 1 (from nodes[i] to nodes[i + 1] when directed).
 * A self-loop is a cycle of one edge, and two parallel undirected edges one
 * of two. False for an acyclic graph (a forest, or a DAG when directed). */
bool gr_cycle(struct graph *, uint32_t edges[GR_EDGES], uint32_t nodes[GR_EDGES + 1], unsigned *length);
#endif
