/* column and tsort engines (task 666); see tabulate.h. Self-contained. */
#include "tabulate.h"

void *memcpy(void *, const void *, size_t);

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

bool tb_add_line(struct tb_table *t, const char *line, size_t bytes)
{
    if (t->lines == TB_LINES || bytes > TB_BYTES - t->used) { return false; }
    memcpy(t->text + t->used, line, bytes);
    t->start[t->lines] = (unsigned)t->used;
    t->length[t->lines++] = (unsigned)bytes;
    t->used += bytes;
    return true;
}

static bool is_separator(char c, const char *separators)
{
    if (!separators) { return c == ' ' || c == '\t'; }
    for (; *separators; ++separators) {
        if (*separators == c) { return true; }
    }
    return false;
}

/* The fields of line i: starts and lengths, at most TB_COLUMNS. */
static unsigned fields(const struct tb_table *t, unsigned i, const char *separators, unsigned *start, unsigned *length)
{
    unsigned n = 0, at = t->start[i], end = at + t->length[i];
    while (at < end && n < TB_COLUMNS) {
        while (at < end && is_separator(t->text[at], separators)) { ++at; }
        if (at >= end) { break; }
        unsigned s = at;
        while (at < end && !is_separator(t->text[at], separators)) { ++at; }
        start[n] = s;
        length[n++] = at - s;
    }
    return n;
}

static bool spaces(unsigned n, tb_write write, void *context)
{
    static const char blank[] = "                                ";
    while (n) {
        unsigned k = n < 32 ? n : 32;
        if (!write(context, blank, k)) { return false; }
        n -= k;
    }
    return true;
}

bool tb_table(const struct tb_table *t, const char *separators, const char *output, tb_write write, void *context)
{
    unsigned widths[TB_COLUMNS] = {0}, start[TB_COLUMNS], length[TB_COLUMNS];
    const char *joiner = output ? output : "  ";
    size_t joiner_bytes = length_of(joiner);
    for (unsigned i = 0; i < t->lines; ++i) {
        unsigned n = fields(t, i, separators, start, length);
        for (unsigned k = 0; k < n; ++k) {
            if (length[k] > widths[k]) { widths[k] = length[k]; }
        }
    }
    for (unsigned i = 0; i < t->lines; ++i) {
        unsigned n = fields(t, i, separators, start, length);
        for (unsigned k = 0; k < n; ++k) {
            if (k && !write(context, joiner, joiner_bytes)) { return false; }
            if (!write(context, t->text + start[k], length[k])) { return false; }
            if (k + 1 < n && !spaces(widths[k] - length[k], write, context)) { return false; }
        }
        if (!write(context, "\n", 1)) { return false; }
    }
    return true;
}

bool tb_fill(const struct tb_table *t, unsigned width, bool rows_first, tb_write write, void *context)
{
    unsigned entries[TB_LINES], count = 0, longest = 0;
    for (unsigned i = 0; i < t->lines; ++i) {
        if (!t->length[i]) { continue; }
        entries[count++] = i;
        if (t->length[i] > longest) { longest = t->length[i]; }
    }
    if (!count) { return true; }
    unsigned cell = (longest + 8) & ~7u, columns = width / cell;
    if (!columns) { columns = 1; }
    unsigned rows = (count + columns - 1) / columns;
    for (unsigned r = 0; r < rows; ++r) {
        for (unsigned c = 0; c < columns; ++c) {
            unsigned index = rows_first ? r * columns + c : c * rows + r;
            if (index >= count) { break; }
            unsigned line = entries[index], next = rows_first ? index + 1 : index + rows;
            if (!write(context, t->text + t->start[line], t->length[line])) { return false; }
            bool last = c + 1 == columns || next >= count;
            for (unsigned at = t->length[line]; !last && at < cell; at = (at + 8) & ~7u) {
                if (!write(context, "\t", 1)) { return false; }
            }
            if (last) { break; }
        }
        if (!write(context, "\n", 1)) { return false; }
    }
    return true;
}

/* tsort ------------------------------------------------------------------- */

void tb_graph_init(struct tb_graph *g)
{
    g->used = 0;
    g->nodes = 0;
    g->edges = 0;
}

static int node(struct tb_graph *g, const char *name, size_t bytes)
{
    for (unsigned i = 0; i < g->nodes; ++i) {
        if (g->name_length[i] != bytes) { continue; }
        bool same = true;
        for (size_t k = 0; k < bytes && same; ++k) { same = g->names[g->name_start[i] + k] == name[k]; }
        if (same) { return (int)i; }
    }
    if (g->nodes == TB_NODES || bytes > TB_BYTES - g->used) { return -1; }
    unsigned id = g->nodes++;
    memcpy(g->names + g->used, name, bytes);
    g->name_start[id] = (unsigned)g->used;
    g->name_length[id] = (unsigned)bytes;
    g->used += bytes;
    g->indegree[id] = 0;
    g->first_edge[id] = TB_EDGES;
    g->done[id] = false;
    return (int)id;
}

bool tb_graph_pair(struct tb_graph *g, const char *a, size_t a_bytes, const char *b, size_t b_bytes)
{
    int from = node(g, a, a_bytes), to = node(g, b, b_bytes);
    if (from < 0 || to < 0) { return false; }
    if (from == to) { return true; }
    if (g->edges == TB_EDGES) { return false; }
    g->edge_to[g->edges] = (unsigned)to;
    g->edge_next[g->edges] = g->first_edge[from];
    g->first_edge[from] = g->edges++;
    ++g->indegree[to];
    return true;
}

static bool write_name(const struct tb_graph *g, unsigned id, const char *prefix, tb_write write, void *context)
{
    return write(context, prefix, length_of(prefix)) &&
        write(context, g->names + g->name_start[id], g->name_length[id]) && write(context, "\n", 1);
}

int tb_tsort(struct tb_graph *g, tb_write out, tb_write diagnostics, void *context)
{
    int result = 0;
    for (unsigned emitted = 0; emitted < g->nodes;) {
        /* The first node, in order of appearance, with no unsorted predecessor. */
        unsigned pick = g->nodes;
        for (unsigned i = 0; i < g->nodes && pick == g->nodes; ++i) {
            if (!g->done[i] && !g->indegree[i]) { pick = i; }
        }
        if (pick == g->nodes) {
            /* A loop: every remaining node has a remaining predecessor, so walking
             * predecessors from the first remaining node must repeat a node, and the
             * repeat lies on a loop. (Successors may lead out of the loop to a node
             * that only follows it.) */
            unsigned start = 0;
            while (g->done[start]) { ++start; }
            static unsigned walk[TB_NODES], predecessor[TB_NODES];
            static bool seen[TB_NODES];
            /* One pass over the edges: each node's first remaining predecessor in order of appearance. */
            for (unsigned i = 0; i < g->nodes; ++i) {
                seen[i] = false;
                predecessor[i] = TB_NODES;
            }
            for (unsigned p = 0; p < g->nodes; ++p) {
                if (g->done[p]) { continue; }
                for (unsigned e = g->first_edge[p]; e != TB_EDGES; e = g->edge_next[e]) {
                    if (predecessor[g->edge_to[e]] == TB_NODES) { predecessor[g->edge_to[e]] = p; }
                }
            }
            unsigned steps = 0, at = start;
            while (!seen[at]) {
                seen[at] = true;
                walk[steps++] = at;
                /* indegree counts remaining predecessors only, so one exists. */
                at = predecessor[at] == TB_NODES ? at : predecessor[at];
            }
            unsigned first = 0;
            while (walk[first] != at) { ++first; }
            /* The walk ran against the edges: report the loop from at along them. */
            if (diagnostics && diagnostics(context, "tsort: input contains a loop:\n", 30)) {
                (void)write_name(g, at, "tsort: ", diagnostics, context);
                for (unsigned i = steps - 1; i > first; --i) {
                    (void)write_name(g, walk[i], "tsort: ", diagnostics, context);
                }
            }
            result = 1;
            pick = at;
        }
        if (!write_name(g, pick, "", out, context)) { return 2; }
        g->done[pick] = true;
        ++emitted;
        for (unsigned e = g->first_edge[pick]; e != TB_EDGES; e = g->edge_next[e]) {
            if (g->indegree[g->edge_to[e]]) { --g->indegree[g->edge_to[e]]; }
        }
    }
    return result;
}
