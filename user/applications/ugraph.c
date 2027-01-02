/* ugraph [-d] COMMAND FILE [FROM [TO]] (task 703): graph algorithms on an
 * edge list read from FILE ('-' for standard input). Each line is
 * "FROM TO [WEIGHT]" (weight 1 when absent) or a lone NODE; '#' starts a
 * comment. Nodes are listed in the order they first appear.
 *   path FILE FROM     the distance from FROM to every node (Dijkstra)
 *   path FILE FROM TO  a shortest path, then its distance
 *   mst FILE           a minimum spanning forest (Kruskal): its edges,
 *                      total weight and number of trees
 *   comp FILE          the connected components, one per line
 *   cycle FILE         a cycle, as its nodes, or "no cycle"
 * -d makes edges directed for path and cycle. Exit status: 0 on success, 1
 * when there is no path or no cycle, 2 for bad input or usage. */
#include "graph.h"
#include "libc.h"
#include "text_io.h"

static struct graph g;
static int64_t distance[GR_NODES];
static int32_t previous[GR_NODES];
static uint32_t list[GR_NODES], cycle_edges[GR_EDGES], cycle_nodes[GR_EDGES + 1];

static int usage(void)
{
    uos_puts("Usage: ugraph [-d] path FILE FROM [TO] | mst FILE | comp FILE | cycle FILE\n");
    return 2;
}

static bool write_name(unsigned node, const char *after)
{ return text_write(g.name[node], strlen(g.name[node])) && text_write(after, strlen(after)); }

static int load(unsigned path_arg)
{
    struct text_reader reader = {.input = text_open_input(path_arg)};
    if (reader.input < 0) {
        uos_puts("ugraph: cannot open input\n");
        return 2;
    }
    unsigned char line[TEXT_LINE_BYTES];
    size_t bytes;
    bool newline;
    unsigned number = 0;
    int status;
    while ((status = text_read_line(&reader, line, &bytes, &newline)) > 0) {
        ++number;
        enum gr_error error = gr_parse_line(&g, (const char *)line, bytes);
        if (error != GR_OK) {
            printf("ugraph: line %u: %s\n", number, gr_error_text(error));
            return file_input_finish(reader.input, 2);
        }
    }
    if (status < 0) {
        (void)text_line_error("ugraph", status);
        return file_input_finish(reader.input, 2);
    }
    return file_input_finish(reader.input, 0);
}

static int node_arg(unsigned index)
{
    char name[GR_NAME + 1];
    int64_t bytes = uos_arg(index, name, sizeof(name));
    int node = bytes > 0 ? gr_find(&g, name, (size_t)bytes) : -1;
    if (node < 0) { printf("ugraph: no node %s\n", bytes > 0 ? name : "(bad name)"); }
    return node;
}

static int shortest(unsigned from_arg, unsigned to_arg)
{
    int from = node_arg(from_arg);
    if (from < 0) { return 2; }
    int to = to_arg ? node_arg(to_arg) : 0;
    if (to < 0) { return 2; }
    if (!gr_shortest(&g, (unsigned)from, distance, previous)) {
        uos_puts("ugraph: a negative edge weight (Dijkstra needs weights of 0 or more)\n");
        return 2;
    }
    if (!to_arg) {
        for (unsigned n = 0; n < g.nodes; ++n) {
            if (distance[n] == GR_UNREACHABLE) {
                printf("%s unreachable\n", g.name[n]);
            } else {
                printf("%s %lld\n", g.name[n], (long long)distance[n]);
            }
        }
        return 0;
    }
    unsigned length = gr_path(previous, (unsigned)from, (unsigned)to, list);
    if (!length) {
        printf("ugraph: no path from %s to %s\n", g.name[from], g.name[to]);
        return 1;
    }
    for (unsigned i = 0; i < length; ++i) {
        if (!write_name(list[i], i + 1 < length ? " " : "\n")) { return 2; }
    }
    printf("distance %lld\n", (long long)distance[to]);
    return 0;
}

static int spanning(void)
{
    unsigned count, trees;
    int64_t weight = gr_spanning(&g, list, &count, &trees);
    for (unsigned i = 0; i < count; ++i) {
        const struct gr_edge *edge = &g.edge[list[i]];
        printf("%s %s %lld\n", g.name[edge->from], g.name[edge->to], (long long)edge->weight);
    }
    printf("total %lld\ntrees %u\n", (long long)weight, trees);
    return 0;
}

static int components(void)
{
    unsigned count = gr_components(&g, list);
    for (unsigned c = 0; c < count; ++c) {
        bool first = true;
        for (unsigned n = 0; n < g.nodes; ++n) {
            if (list[n] != c) { continue; }
            if ((!first && !text_write(" ", 1)) || !write_name(n, "")) { return 2; }
            first = false;
        }
        if (!text_write("\n", 1)) { return 2; }
    }
    return 0;
}

static int cycle(void)
{
    unsigned length;
    if (!gr_cycle(&g, cycle_edges, cycle_nodes, &length)) {
        uos_puts("no cycle\n");
        return 1;
    }
    for (unsigned i = 0; i <= length; ++i) {
        if (!write_name(cycle_nodes[i], i < length ? " " : "\n")) { return 2; }
    }
    return 0;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    char arg[8];
    bool directed = false;
    if (at < argc && uos_arg(at, arg, sizeof(arg)) > 0 && !strcmp(arg, "-d")) {
        directed = true;
        ++at;
    }
    if (at + 2 > argc || uos_arg(at, arg, sizeof(arg)) <= 0) { return usage(); }
    unsigned rest = (unsigned)argc - at - 2; /* arguments after FILE */
    bool path = !strcmp(arg, "path");
    if (path ? rest < 1 || rest > 2 : rest || (strcmp(arg, "mst") && strcmp(arg, "comp") && strcmp(arg, "cycle"))) {
        return usage();
    }
    gr_init(&g, directed);
    int status = load(at + 1);
    if (status) { return status; }
    if (path) { return shortest(at + 2, rest == 2 ? at + 3 : 0); }
    if (!strcmp(arg, "mst")) { return spanning(); }
    if (!strcmp(arg, "comp")) { return components(); }
    return cycle();
}
