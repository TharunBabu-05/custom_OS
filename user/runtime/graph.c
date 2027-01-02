/* ugraph (task 703); see graph.h. Names are found through an open
 * addressing hash table. Edges at each node are listed by a counting sort
 * (both ends of an undirected edge, the tail of a directed one). Dijkstra
 * picks the nearest unfinished node by a scan, O(V^2 + E), which suits
 * GR_NODES nodes. Kruskal sorts edges by weight with a stable merge sort
 * and joins trees with union-find. Cycles are found by an iterative depth
 * first search: an edge back to a node still on the stack closes one. */
#include "graph.h"

enum { NONE = 0xffffffffu };

const char *gr_error_text(enum gr_error error)
{
    switch (error) {
        case GR_OK: return "ok";
        case GR_SYNTAX: return "expected FROM TO [WEIGHT]";
        case GR_NAME_LONG: return "node name too long";
        case GR_NODES_FULL: return "too many nodes";
        case GR_EDGES_FULL: return "too many edges";
        default: return "bad weight";
    }
}

void gr_init(struct graph *g, bool directed)
{
    g->directed = directed;
    g->built = false;
    g->nodes = g->edges = 0;
    for (unsigned i = 0; i < GR_SLOTS; ++i) { g->slot[i] = 0; }
}

static uint32_t hash(const char *name, size_t bytes)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < bytes; ++i) { h = (h ^ (unsigned char)name[i]) * 16777619u; }
    return h;
}

static bool same_name(const char *stored, const char *name, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (stored[i] != name[i]) { return false; }
    }
    return !stored[bytes];
}

/* The slot holding name, or the free slot where it would go. */
static unsigned slot_of(const struct graph *g, const char *name, size_t bytes)
{
    unsigned at = hash(name, bytes) & (GR_SLOTS - 1);
    while (g->slot[at] && !same_name(g->name[g->slot[at] - 1], name, bytes)) { at = (at + 1) & (GR_SLOTS - 1); }
    return at;
}

int gr_find(const struct graph *g, const char *name, size_t bytes)
{
    if (!bytes || bytes >= GR_NAME) { return -1; }
    return (int)g->slot[slot_of(g, name, bytes)] - 1;
}

int gr_node(struct graph *g, const char *name, size_t bytes)
{
    if (!bytes || bytes >= GR_NAME) { return -1; }
    unsigned at = slot_of(g, name, bytes);
    if (g->slot[at]) { return g->slot[at] - 1; }
    if (g->nodes == GR_NODES) { return -1; }
    for (size_t i = 0; i < bytes; ++i) { g->name[g->nodes][i] = name[i]; }
    g->name[g->nodes][bytes] = 0;
    g->slot[at] = (uint16_t)(g->nodes + 1);
    g->built = false;
    return (int)g->nodes++;
}

bool gr_add_edge(struct graph *g, unsigned from, unsigned to, int64_t weight)
{
    if (g->edges == GR_EDGES || from >= g->nodes || to >= g->nodes || weight > GR_WEIGHT_MAX ||
        weight < -GR_WEIGHT_MAX) {
        return false;
    }
    g->edge[g->edges++] = (struct gr_edge){from, to, weight};
    g->built = false;
    return true;
}

static bool blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static bool parse_weight(const char *text, size_t bytes, int64_t *out)
{
    size_t i = 0;
    bool negative = false;
    if (bytes && (text[0] == '-' || text[0] == '+')) {
        negative = text[0] == '-';
        i = 1;
    }
    if (i == bytes) { return false; }
    int64_t value = 0;
    for (; i < bytes; ++i) {
        if (text[i] < '0' || text[i] > '9') { return false; }
        value = value * 10 + (text[i] - '0');
        if (value > GR_WEIGHT_MAX) { return false; }
    }
    *out = negative ? -value : value;
    return true;
}

enum gr_error gr_parse_line(struct graph *g, const char *line, size_t bytes)
{
    const char *word[3];
    size_t length[3];
    unsigned words = 0;
    for (size_t i = 0; i < bytes && line[i] != '#';) {
        if (blank(line[i])) {
            ++i;
            continue;
        }
        if (words == 3) { return GR_SYNTAX; }
        word[words] = line + i;
        while (i < bytes && !blank(line[i]) && line[i] != '#') { ++i; }
        length[words] = (size_t)(line + i - word[words]);
        ++words;
    }
    if (!words) { return GR_OK; }
    int64_t weight = 1;
    if (words == 3 && !parse_weight(word[2], length[2], &weight)) { return GR_BAD_WEIGHT; }
    for (unsigned w = 0; w < words && w < 2; ++w) {
        if (length[w] >= GR_NAME) { return GR_NAME_LONG; }
    }
    int from = gr_node(g, word[0], length[0]);
    if (from < 0) { return GR_NODES_FULL; }
    if (words == 1) { return GR_OK; }
    int to = gr_node(g, word[1], length[1]);
    if (to < 0) { return GR_NODES_FULL; }
    return gr_add_edge(g, (unsigned)from, (unsigned)to, weight) ? GR_OK : GR_EDGES_FULL;
}

/* Edges that can be followed from each node, grouped by node. */
static void build(struct graph *g)
{
    if (g->built) { return; }
    for (unsigned n = 0; n <= g->nodes; ++n) { g->first[n] = 0; }
    for (unsigned e = 0; e < g->edges; ++e) {
        ++g->first[g->edge[e].from + 1];
        if (!g->directed && g->edge[e].from != g->edge[e].to) { ++g->first[g->edge[e].to + 1]; }
    }
    for (unsigned n = 0; n < g->nodes; ++n) {
        g->first[n + 1] += g->first[n];
        g->next[n] = g->first[n];
    }
    for (unsigned e = 0; e < g->edges; ++e) {
        g->adjacent[g->next[g->edge[e].from]++] = e;
        if (!g->directed && g->edge[e].from != g->edge[e].to) { g->adjacent[g->next[g->edge[e].to]++] = e; }
    }
    g->built = true;
}

static uint32_t other_end(const struct gr_edge *edge, uint32_t node)
{ return edge->from == node ? edge->to : edge->from; }

bool gr_shortest(struct graph *g, unsigned source, int64_t distance[GR_NODES], int32_t previous[GR_NODES])
{
    for (unsigned e = 0; e < g->edges; ++e) {
        if (g->edge[e].weight < 0) { return false; }
    }
    build(g);
    for (unsigned n = 0; n < g->nodes; ++n) {
        distance[n] = GR_UNREACHABLE;
        previous[n] = -1;
        g->color[n] = 0;
    }
    if (source >= g->nodes) { return true; }
    distance[source] = 0;
    for (;;) {
        unsigned u = NONE;
        for (unsigned n = 0; n < g->nodes; ++n) {
            if (!g->color[n] && distance[n] != GR_UNREACHABLE && (u == NONE || distance[n] < distance[u])) { u = n; }
        }
        if (u == NONE) { return true; }
        g->color[u] = 1;
        for (uint32_t at = g->first[u]; at < g->first[u + 1]; ++at) {
            const struct gr_edge *edge = &g->edge[g->adjacent[at]];
            uint32_t v = g->directed ? edge->to : other_end(edge, u);
            int64_t d = distance[u] + edge->weight;
            if (d < distance[v]) {
                distance[v] = d;
                previous[v] = (int32_t)u;
            }
        }
    }
}

unsigned gr_path(const int32_t previous[GR_NODES], unsigned source, unsigned target, uint32_t path[GR_NODES])
{
    unsigned length = 1;
    for (unsigned n = target; n != source; n = (unsigned)previous[n]) {
        if (previous[n] < 0 || length == GR_NODES) { return 0; }
        ++length;
    }
    unsigned at = length;
    for (unsigned n = target;; n = (unsigned)previous[n]) {
        path[--at] = n;
        if (n == source) { break; }
    }
    return length;
}

static uint32_t find(uint32_t parent[], uint32_t n)
{
    while (parent[n] != n) {
        parent[n] = parent[parent[n]];
        n = parent[n];
    }
    return n;
}

/* Joins the trees of a and b (union by size, sizes in next[]); false when
 * they are one tree already. */
static bool join(struct graph *g, uint32_t a, uint32_t b)
{
    a = find(g->parent, a);
    b = find(g->parent, b);
    if (a == b) { return false; }
    if (g->next[a] < g->next[b]) {
        uint32_t t = a;
        a = b;
        b = t;
    }
    g->parent[b] = a;
    g->next[a] += g->next[b];
    return true;
}

static void forest_init(struct graph *g)
{
    for (unsigned n = 0; n < g->nodes; ++n) {
        g->parent[n] = n;
        g->next[n] = 1;
    }
}

static bool before(const struct graph *g, uint32_t a, uint32_t b)
{ return g->edge[a].weight < g->edge[b].weight || (g->edge[a].weight == g->edge[b].weight && a < b); }

/* Bottom-up merge sort of edge indices by weight, then index. */
static void sort_edges(struct graph *g)
{
    uint32_t *from = g->order, *to = g->scratch;
    for (unsigned i = 0; i < g->edges; ++i) { from[i] = i; }
    for (unsigned width = 1; width < g->edges; width *= 2) {
        for (unsigned lo = 0; lo < g->edges; lo += 2 * width) {
            unsigned mid = lo + width < g->edges ? lo + width : g->edges;
            unsigned hi = mid + width < g->edges ? mid + width : g->edges;
            unsigned a = lo, b = mid, k = lo;
            while (a < mid && b < hi) { to[k++] = before(g, from[b], from[a]) ? from[b++] : from[a++]; }
            while (a < mid) { to[k++] = from[a++]; }
            while (b < hi) { to[k++] = from[b++]; }
        }
        uint32_t *t = from;
        from = to;
        to = t;
    }
    if (from != g->order) {
        for (unsigned i = 0; i < g->edges; ++i) { g->order[i] = from[i]; }
    }
}

int64_t gr_spanning(struct graph *g, uint32_t chosen[GR_NODES], unsigned *count, unsigned *trees)
{
    sort_edges(g);
    forest_init(g);
    int64_t total = 0;
    unsigned taken = 0;
    for (unsigned i = 0; i < g->edges; ++i) {
        const struct gr_edge *edge = &g->edge[g->order[i]];
        if (join(g, edge->from, edge->to)) {
            chosen[taken++] = g->order[i];
            total += edge->weight;
        }
    }
    *count = taken;
    *trees = g->nodes - taken;
    return total;
}

unsigned gr_components(struct graph *g, uint32_t component[GR_NODES])
{
    forest_init(g);
    for (unsigned e = 0; e < g->edges; ++e) { (void)join(g, g->edge[e].from, g->edge[e].to); }
    for (unsigned n = 0; n < g->nodes; ++n) { g->via[n] = NONE; }
    unsigned count = 0;
    for (unsigned n = 0; n < g->nodes; ++n) {
        uint32_t root = find(g->parent, n);
        if (g->via[root] == NONE) { g->via[root] = count++; }
        component[n] = g->via[root];
    }
    return count;
}

bool gr_cycle(struct graph *g, uint32_t edges[GR_EDGES], uint32_t nodes[GR_EDGES + 1], unsigned *length)
{
    build(g);
    uint32_t *stack = g->order;
    for (unsigned n = 0; n < g->nodes; ++n) { g->color[n] = 0; }
    for (unsigned start = 0; start < g->nodes; ++start) {
        if (g->color[start]) { continue; }
        unsigned depth = 0;
        stack[depth++] = start;
        g->color[start] = 1;
        g->via[start] = NONE;
        g->next[start] = g->first[start];
        while (depth) {
            uint32_t u = stack[depth - 1];
            if (g->next[u] == g->first[u + 1]) {
                g->color[u] = 2;
                --depth;
                continue;
            }
            uint32_t e = g->adjacent[g->next[u]++];
            if (!g->directed && e == g->via[u]) { continue; } /* the edge that led here */
            uint32_t v = g->directed ? g->edge[e].to : other_end(&g->edge[e], u);
            if (!g->color[v]) {
                g->color[v] = 1;
                g->via[v] = e;
                g->parent[v] = u;
                g->next[v] = g->first[v];
                stack[depth++] = v;
            } else if (g->color[v] == 1) {
                /* v is on the stack: the path v ... u and e close a cycle. */
                unsigned steps = 0;
                for (uint32_t n = u; n != v; n = g->parent[n]) { ++steps; }
                nodes[0] = v;
                nodes[steps + 1] = v;
                edges[steps] = e;
                unsigned i = steps;
                for (uint32_t n = u; n != v; n = g->parent[n], --i) {
                    nodes[i] = n;
                    edges[i - 1] = g->via[n];
                }
                *length = steps + 1;
                return true;
            }
        }
    }
    return false;
}
