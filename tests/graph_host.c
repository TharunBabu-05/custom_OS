/* ugraph (task 703): textbook examples (CLRS figures 24.6 and 23.4), edge
 * list parsing, and random graphs checked against brute force: Floyd-
 * Warshall distances, the lightest of all spanning edge subsets, components
 * and cycles from transitive closures. */
#include "graph.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static struct graph g;
static int64_t distance[GR_NODES];
static int32_t previous[GR_NODES];
static uint32_t path[GR_NODES], chosen[GR_NODES], component[GR_NODES], cycle_edges[GR_EDGES], cycle_nodes[GR_EDGES + 1];

static void load(const char *text)
{
    const char *line = text;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t bytes = end ? (size_t)(end - line) : strlen(line);
        if (gr_parse_line(&g, line, bytes) != GR_OK) { printf("bad line %.*s\n", (int)bytes, line); }
        line += bytes + (end != NULL);
    }
}

static int node(const char *name) { return gr_find(&g, name, strlen(name)); }

static uint32_t state = 703;
static uint32_t next_random(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

enum { SMALL = 64 };
#define INF INT64_MAX
static int64_t fw[SMALL][SMALL];
static bool reach[SMALL][SMALL];

/* Floyd-Warshall over the graph's edges, following directions if directed. */
static void floyd(void)
{
    unsigned n = g.nodes;
    for (unsigned i = 0; i < n; ++i) {
        for (unsigned j = 0; j < n; ++j) { fw[i][j] = i == j ? 0 : INF; }
    }
    for (unsigned e = 0; e < g.edges; ++e) {
        struct gr_edge *x = &g.edge[e];
        if (x->weight < fw[x->from][x->to]) { fw[x->from][x->to] = x->weight; }
        if (!g.directed && x->weight < fw[x->to][x->from]) { fw[x->to][x->from] = x->weight; }
    }
    for (unsigned k = 0; k < n; ++k) {
        for (unsigned i = 0; i < n; ++i) {
            for (unsigned j = 0; j < n; ++j) {
                if (fw[i][k] != INF && fw[k][j] != INF && fw[i][k] + fw[k][j] < fw[i][j]) {
                    fw[i][j] = fw[i][k] + fw[k][j];
                }
            }
        }
    }
}

/* Transitive closure (paths of one edge or more), skipping edge skip. */
static void closure(bool directed, unsigned skip)
{
    unsigned n = g.nodes;
    memset(reach, 0, sizeof(reach));
    for (unsigned e = 0; e < g.edges; ++e) {
        if (e == skip) { continue; }
        reach[g.edge[e].from][g.edge[e].to] = true;
        if (!directed) { reach[g.edge[e].to][g.edge[e].from] = true; }
    }
    for (unsigned k = 0; k < n; ++k) {
        for (unsigned i = 0; i < n; ++i) {
            for (unsigned j = 0; j < n; ++j) { reach[i][j] = reach[i][j] || (reach[i][k] && reach[k][j]); }
        }
    }
}

static bool has_cycle_brute(void)
{
    if (g.directed) {
        closure(true, GR_EDGES);
        for (unsigned i = 0; i < g.nodes; ++i) {
            if (reach[i][i]) { return true; }
        }
        return false;
    }
    for (unsigned e = 0; e < g.edges; ++e) {
        if (g.edge[e].from == g.edge[e].to) { return true; }
        closure(false, e);
        if (reach[g.edge[e].from][g.edge[e].to]) { return true; }
    }
    return false;
}

static unsigned uf[SMALL];
static unsigned uf_find(unsigned n)
{
    while (uf[n] != n) { n = uf[n]; }
    return n;
}

/* The lightest acyclic edge subset with the most edges, over all subsets. */
static int64_t spanning_brute(unsigned *most)
{
    int64_t best = INF;
    *most = 0;
    for (uint32_t mask = 0; mask < (1u << g.edges); ++mask) {
        for (unsigned i = 0; i < g.nodes; ++i) { uf[i] = i; }
        bool acyclic = true;
        unsigned count = 0;
        int64_t sum = 0;
        for (unsigned e = 0; e < g.edges && acyclic; ++e) {
            if (!(mask & (1u << e))) { continue; }
            unsigned a = uf_find(g.edge[e].from), b = uf_find(g.edge[e].to);
            acyclic = a != b;
            uf[a] = b;
            ++count;
            sum += g.edge[e].weight;
        }
        if (!acyclic) { continue; }
        if (count > *most) {
            *most = count;
            best = sum;
        } else if (count == *most && sum < best) {
            best = sum;
        }
    }
    return best;
}

static bool edge_joins(unsigned e, unsigned a, unsigned b)
{
    const struct gr_edge *x = &g.edge[e];
    return (x->from == a && x->to == b) || (!g.directed && x->from == b && x->to == a);
}

static bool cycle_valid(unsigned length)
{
    if (!length || length > g.nodes || cycle_nodes[length] != cycle_nodes[0]) { return false; }
    for (unsigned i = 0; i < length; ++i) {
        if (cycle_edges[i] >= g.edges || !edge_joins(cycle_edges[i], cycle_nodes[i], cycle_nodes[i + 1])) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (cycle_edges[j] == cycle_edges[i] || cycle_nodes[j] == cycle_nodes[i]) { return false; }
        }
    }
    return true;
}

static bool shortest_valid(unsigned source)
{
    if (!gr_shortest(&g, source, distance, previous)) { return false; }
    floyd();
    for (unsigned t = 0; t < g.nodes; ++t) {
        int64_t want = fw[source][t];
        if ((want == INF) != (distance[t] == GR_UNREACHABLE) || (want != INF && want != distance[t])) { return false; }
        unsigned length = gr_path(previous, source, t, path);
        if (want == INF) {
            if (length) { return false; }
            continue;
        }
        if (!length || path[0] != source || path[length - 1] != t) { return false; }
        for (unsigned i = 0; i + 1 < length; ++i) {
            bool tight = false;
            for (unsigned e = 0; e < g.edges && !tight; ++e) {
                tight = edge_joins(e, path[i], path[i + 1]) &&
                    distance[path[i + 1]] == distance[path[i]] + g.edge[e].weight;
            }
            if (!tight) { return false; }
        }
    }
    return true;
}

static void random_graph(unsigned nodes, unsigned edges, bool directed, int low, int high)
{
    gr_init(&g, directed);
    char name[8];
    for (unsigned i = 0; i < nodes; ++i) {
        snprintf(name, sizeof(name), "n%u", i);
        (void)gr_node(&g, name, strlen(name));
    }
    for (unsigned e = 0; e < edges; ++e) {
        unsigned a = next_random() % nodes, b = next_random() % 5 ? next_random() % nodes : a;
        (void)gr_add_edge(&g, a, b, low + (int)(next_random() % (unsigned)(high - low + 1)));
    }
}

int main(void)
{
    /* CLRS figure 24.6: Dijkstra from s. */
    gr_init(&g, true);
    load("s t 10\ns y 5\nt x 1\nt y 2\ny t 3\ny x 9\ny z 2\nx z 4\nz x 6\nz s 7\n");
    check("CLRS 24.6 parsed", g.nodes == 5 && g.edges == 10);
    int s = node("s");
    check("CLRS 24.6 runs", gr_shortest(&g, (unsigned)s, distance, previous));
    check(
        "CLRS 24.6 distances",
        distance[node("t")] == 8 && distance[node("x")] == 9 && distance[node("y")] == 5 && distance[node("z")] == 7 &&
            distance[s] == 0);
    unsigned length = gr_path(previous, (unsigned)s, (unsigned)node("x"), path);
    check(
        "CLRS 24.6 path s y t x",
        length == 4 && (int)path[0] == s && (int)path[1] == node("y") && (int)path[2] == node("t") &&
            (int)path[3] == node("x"));
    check("CLRS 24.6 has a cycle", gr_cycle(&g, cycle_edges, cycle_nodes, &length) && cycle_valid(length));

    /* CLRS figure 23.4: Kruskal's minimum spanning tree weighs 37. */
    gr_init(&g, false);
    load("a b 4\na h 8\nb c 8\nb h 11\nc d 7\nc f 4\nc i 2\nd e 9\nd f 14\ne f 10\nf g 2\ng h 1\ng i 6\nh i 7\n");
    unsigned count, trees;
    int64_t weight = gr_spanning(&g, chosen, &count, &trees);
    check("CLRS 23.4 weight 37", weight == 37 && count == 8 && trees == 1);
    check("CLRS 23.4 first edge g-h", g.edge[chosen[0]].weight == 1);
    check("CLRS 23.4 one component", gr_components(&g, component) == 1);

    /* Parsing. */
    gr_init(&g, false);
    check("comment only", gr_parse_line(&g, "  # nothing\r", 12) == GR_OK && !g.nodes);
    check("lone node", gr_parse_line(&g, "solo", 4) == GR_OK && g.nodes == 1 && !g.edges);
    check("default weight", gr_parse_line(&g, "a\tb # ab", 8) == GR_OK && g.edges == 1 && g.edge[0].weight == 1);
    check("signed weight", gr_parse_line(&g, "b c -12", 7) == GR_OK && g.edge[1].weight == -12);
    check("plus weight", gr_parse_line(&g, "c a +1000000000000", 18) == GR_OK && g.edge[2].weight == 1000000000000);
    check("weight too big", gr_parse_line(&g, "c a 1000000000001", 17) == GR_BAD_WEIGHT);
    check(
        "bad weight",
        gr_parse_line(&g, "c a 1x", 6) == GR_BAD_WEIGHT && gr_parse_line(&g, "c a -", 5) == GR_BAD_WEIGHT);
    check("four words", gr_parse_line(&g, "a b 1 2", 7) == GR_SYNTAX);
    char long_name[40];
    memset(long_name, 'x', 32);
    memcpy(long_name + 32, " y", 3);
    check("long name", gr_parse_line(&g, long_name, 34) == GR_NAME_LONG);
    check("31-byte name", gr_parse_line(&g, long_name + 1, 33) == GR_OK && g.nodes == 6);
    check("names kept", node("solo") == 0 && node("a") == 1 && node("b") == 2 && node("c") == 3 && node("zz") < 0);
    check(
        "components",
        gr_components(&g, component) == 3 && component[0] == 0 && component[1] == 1 && component[3] == 1 &&
            component[4] == 2 && component[5] == 2);
    check("triangle is a cycle", gr_cycle(&g, cycle_edges, cycle_nodes, &length) && length == 3 && cycle_valid(length));
    check("negative refused", !gr_shortest(&g, 1, distance, previous));
    gr_init(&g, false);
    char name[16];
    bool ok = true;
    for (unsigned i = 0; i < GR_NODES; ++i) {
        int n = snprintf(name, sizeof(name), "v%u", i);
        ok = ok && gr_parse_line(&g, name, (size_t)n) == GR_OK;
    }
    check(
        "node limit",
        ok && g.nodes == GR_NODES && gr_parse_line(&g, "extra", 5) == GR_NODES_FULL && gr_find(&g, "v1023", 5) == 1023);
    for (unsigned i = 0; i < GR_EDGES; ++i) { ok = ok && gr_add_edge(&g, i % GR_NODES, (i * 7 + 1) % GR_NODES, i); }
    check("edge limit", ok && gr_parse_line(&g, "v1 v2", 5) == GR_EDGES_FULL);
    check("big graph runs", gr_shortest(&g, 0, distance, previous) && distance[0] == 0);

    /* Paths, cycles and components on a chain, a DAG and parallel edges. */
    gr_init(&g, true);
    load("a b\nb c\na c 5\nc d\n");
    check("DAG has no cycle", !gr_cycle(&g, cycle_edges, cycle_nodes, &length));
    check(
        "unreachable",
        gr_shortest(&g, (unsigned)node("d"), distance, previous) && distance[node("a")] == GR_UNREACHABLE &&
            !gr_path(previous, 3, 0, path));
    check("self path", gr_path(previous, 3, 3, path) == 1 && path[0] == 3);
    load("d d 1\n");
    check("self-loop cycle", gr_cycle(&g, cycle_edges, cycle_nodes, &length) && length == 1 && cycle_edges[0] == 4);
    gr_init(&g, false);
    load("a b 2\nb a 3\n");
    check(
        "parallel edges cycle", gr_cycle(&g, cycle_edges, cycle_nodes, &length) && length == 2 && cycle_valid(length));
    check("parallel edges tree", gr_spanning(&g, chosen, &count, &trees) == 2 && count == 1 && chosen[0] == 0);

    /* Random graphs against brute force. */
    unsigned cycles = 0, acyclic = 0, forests = 0;
    for (unsigned round = 0; round < 3000; ++round) {
        bool directed = next_random() & 1;
        unsigned nodes = 1 + next_random() % 8, edges = next_random() % 13;
        bool negative = next_random() % 3 == 0;
        random_graph(nodes, edges, directed, negative ? -5 : 0, 9);
        char label[64];
        unsigned source = next_random() % nodes;
        snprintf(label, sizeof(label), "round %u shortest", round);
        bool has_negative = false;
        for (unsigned e = 0; e < g.edges; ++e) { has_negative = has_negative || g.edge[e].weight < 0; }
        check(label, has_negative ? !gr_shortest(&g, source, distance, previous) : shortest_valid(source));
        unsigned most;
        int64_t best = spanning_brute(&most);
        weight = gr_spanning(&g, chosen, &count, &trees);
        for (unsigned i = 0; i < nodes; ++i) { uf[i] = i; }
        int64_t sum = 0;
        ok = count == most && trees == nodes - most && weight == best;
        for (unsigned i = 0; i < count && ok; ++i) {
            unsigned a = uf_find(g.edge[chosen[i]].from), b = uf_find(g.edge[chosen[i]].to);
            ok = a != b;
            uf[a] = b;
            sum += g.edge[chosen[i]].weight;
        }
        snprintf(label, sizeof(label), "round %u spanning", round);
        check(label, ok && sum == weight);
        forests += trees > 1;
        unsigned found = gr_components(&g, component);
        closure(false, GR_EDGES);
        ok = found == trees;
        for (unsigned i = 0; i < nodes && ok; ++i) {
            for (unsigned j = 0; j < nodes && ok; ++j) {
                ok = (component[i] == component[j]) == (i == j || reach[i][j]);
            }
            /* Components are numbered in the order of their first node. */
            unsigned highest = 0;
            for (unsigned j = 0; j < i; ++j) { highest = component[j] + 1 > highest ? component[j] + 1 : highest; }
            ok = ok && component[i] <= highest;
        }
        snprintf(label, sizeof(label), "round %u components", round);
        check(label, ok);
        bool want = has_cycle_brute();
        bool got = gr_cycle(&g, cycle_edges, cycle_nodes, &length);
        snprintf(label, sizeof(label), "round %u cycle", round);
        check(label, want == got && (!got || cycle_valid(length)));
        cycles += got;
        acyclic += !got;
    }
    printf("random graphs: %u with cycles, %u acyclic, %u forests of several trees\n", cycles, acyclic, forests);
    check("random graphs cover both", cycles > 400 && acyclic > 400 && forests > 400);

    /* Larger random graphs: Dijkstra against Floyd-Warshall, from every node. */
    for (unsigned round = 0; round < 40; ++round) {
        random_graph(20 + next_random() % 44, next_random() % 400, round & 1, 0, 1000);
        ok = true;
        for (unsigned source = 0; source < g.nodes && ok; ++source) { ok = shortest_valid(source); }
        check("large shortest", ok);
        closure(false, GR_EDGES);
        unsigned found = gr_components(&g, component);
        for (unsigned i = 0; i < g.nodes && ok; ++i) {
            for (unsigned j = 0; j < g.nodes && ok; ++j) {
                ok = (component[i] == component[j]) == (i == j || reach[i][j]);
            }
        }
        check("large components", ok && found >= 1);
    }

    printf("%u of %u graph cases passed\n", total - failed, total);
    return failed ? 1 : 0;
}
