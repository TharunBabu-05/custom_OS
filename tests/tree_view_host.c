/* tree's layout (task 708) on an in-memory tree. The expected text was
 * computed with Python: the same tree built on disk, walked with
 * os.scandir, sorted, and printed in tree 2.x's layout and report. */
#include "tree_view.h"
#include <stdio.h>
#include <string.h>

struct node {
    const char *path; /* relative to the root; "" is the root */
    bool directory, unreadable;
    uint64_t bytes;
};

/* Deliberately out of order, so that the sort is tested. */
static const struct node tree_nodes[] = {
    {"", true, false, 4096},
    {"c", true, false, 4096},
    {"a/y", false, false, 0},
    {"b.txt", false, false, 5},
    {"a/sub/more", true, false, 512},
    {".git", true, false, 4096},
    {"a", true, false, 4096},
    {"d", true, false, 64},
    {"c/z1", false, false, 1},
    {"a/sub/more/end", false, false, 4},
    {"Zed", false, false, 7},
    {"a/sub", true, false, 4096},
    {"c/.z0", false, false, 2},
    {".hidden", false, false, 3},
    {"a/x.c", false, false, 120},
    {".git/config", false, false, 10},
    {"a/sub/deep.txt", false, false, 1},
};

struct store {
    const struct node *nodes;
    unsigned count;
    unsigned extra; /* synthetic files in "many" */
    unsigned calls;
};

static const char *relative(const char *path)
{
    static char copy[TV_PATH_BYTES];
    if (!strcmp(path, ".")) { return ""; }
    if (!strncmp(path, "./", 2)) { path += 2; }
    size_t n = strlen(path);
    while (n && path[n - 1] == '/') { --n; }
    snprintf(copy, sizeof(copy), "%.*s", (int)n, path);
    return copy;
}

static bool parent_is(const char *path, const char *parent)
{
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 0;
    return *path && strlen(parent) == n && !strncmp(path, parent, n);
}

static void fill(struct tv_entry *entry, const struct node *node)
{
    const char *slash = strrchr(node->path, '/');
    snprintf(entry->name, sizeof(entry->name), "%s", slash ? slash + 1 : node->path);
    entry->bytes = node->bytes;
    entry->directory = node->directory;
}

static int store_stat(void *context, const char *path, struct tv_entry *entry)
{
    struct store *s = context;
    path = relative(path);
    for (unsigned i = 0; i < s->count; ++i) {
        if (!strcmp(s->nodes[i].path, path)) {
            fill(entry, &s->nodes[i]);
            return 0;
        }
    }
    return -1;
}

static int store_list(void *context, const char *path, unsigned index, struct tv_entry *entry)
{
    struct store *s = context;
    ++s->calls;
    path = relative(path);
    for (unsigned i = 0; i < s->count; ++i) {
        if (!strcmp(s->nodes[i].path, path) && s->nodes[i].unreadable) { return -1; }
    }
    if (!strcmp(path, "many")) {
        if (index >= s->extra) { return 0; }
        snprintf(entry->name, sizeof(entry->name), "f%05u", s->extra - 1 - index);
        entry->bytes = index;
        entry->directory = false;
        return 1;
    }
    for (unsigned i = 0; i < s->count; ++i) {
        if (parent_is(s->nodes[i].path, path) && !index--) {
            fill(entry, &s->nodes[i]);
            return 1;
        }
    }
    return 0;
}

static char output[65536];
static size_t used;
static size_t write_limit = sizeof(output);
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > write_limit - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static struct tv_tree tree;
static enum tv_result run(struct store *s, struct tv_options options, const char *const *roots, unsigned count)
{
    struct tv_source source = {store_stat, store_list, collect, s};
    used = 0;
    output[0] = 0;
    tv_init(&tree, &options, &source);
    for (unsigned i = 0; i < count; ++i) {
        enum tv_result result = tv_print(&tree, roots[i]);
        if (result != TV_OK) { return result; }
    }
    return tv_report(&tree) ? TV_OK : TV_WRITE;
}

static void expect(const char *name, struct tv_options options, const char *root, const char *text)
{
    struct store s = {tree_nodes, sizeof(tree_nodes) / sizeof(tree_nodes[0]), 0, 0};
    enum tv_result result = run(&s, options, &root, 1);
    bool ok = result == TV_OK && !strcmp(output, text);
    check(name, ok);
    if (!ok) { printf("  result %d, got:\n%s\n  expected:\n%s\n", result, output, text); }
}

static const char *const expected[] = {
    /* plain */
    ".\n"
    "|-- Zed\n"
    "|-- a\n"
    "|   |-- sub\n"
    "|   |   |-- deep.txt\n"
    "|   |   `-- more\n"
    "|   |       `-- end\n"
    "|   |-- x.c\n"
    "|   `-- y\n"
    "|-- b.txt\n"
    "|-- c\n"
    "|   `-- z1\n"
    "`-- d\n"
    "\n"
    "5 directories, 7 files\n",
    /* all */
    ".\n"
    "|-- .git\n"
    "|   `-- config\n"
    "|-- .hidden\n"
    "|-- Zed\n"
    "|-- a\n"
    "|   |-- sub\n"
    "|   |   |-- deep.txt\n"
    "|   |   `-- more\n"
    "|   |       `-- end\n"
    "|   |-- x.c\n"
    "|   `-- y\n"
    "|-- b.txt\n"
    "|-- c\n"
    "|   |-- .z0\n"
    "|   `-- z1\n"
    "`-- d\n"
    "\n"
    "6 directories, 10 files\n",
    /* dirs */
    ".\n"
    "|-- a\n"
    "|   `-- sub\n"
    "|       `-- more\n"
    "|-- c\n"
    "`-- d\n"
    "\n"
    "5 directories\n",
    /* sizes */
    "[       4096]  .\n"
    "|-- [          7]  Zed\n"
    "|-- [       4096]  a\n"
    "|   |-- [       4096]  sub\n"
    "|   |   |-- [          1]  deep.txt\n"
    "|   |   `-- [        512]  more\n"
    "|   |       `-- [          4]  end\n"
    "|   |-- [        120]  x.c\n"
    "|   `-- [          0]  y\n"
    "|-- [          5]  b.txt\n"
    "|-- [       4096]  c\n"
    "|   `-- [          1]  z1\n"
    "`-- [         64]  d\n"
    "\n"
    "5 directories, 7 files\n",
    /* level1 */
    ".\n"
    "|-- Zed\n"
    "|-- a\n"
    "|-- b.txt\n"
    "|-- c\n"
    "`-- d\n"
    "\n"
    "3 directories, 2 files\n",
    /* level2_all */
    ".\n"
    "|-- .git\n"
    "|   `-- config\n"
    "|-- .hidden\n"
    "|-- Zed\n"
    "|-- a\n"
    "|   |-- sub\n"
    "|   |-- x.c\n"
    "|   `-- y\n"
    "|-- b.txt\n"
    "|-- c\n"
    "|   |-- .z0\n"
    "|   `-- z1\n"
    "`-- d\n"
    "\n"
    "5 directories, 8 files\n",
    /* dirs_level1 */
    ".\n"
    "|-- a\n"
    "|-- c\n"
    "`-- d\n"
    "\n"
    "3 directories\n",
    /* utf8 */
    ".\n"
    "\342\224\234\342\224\200\342\224\200 Zed\n"
    "\342\224\234\342\224\200\342\224\200 a\n"
    "\342\224\202\302\240\302\240 \342\224\234\342\224\200\342\224\200 sub\n"
    "\342\224\202\302\240\302\240 \342\224\202\302\240\302\240 \342\224\234\342\224\200\342\224\200 deep.txt\n"
    "\342\224\202\302\240\302\240 \342\224\202\302\240\302\240 \342\224\224\342\224\200\342\224\200 more\n"
    "\342\224\202\302\240\302\240 \342\224\202\302\240\302\240     \342\224\224\342\224\200\342\224\200 end\n"
    "\342\224\202\302\240\302\240 \342\224\234\342\224\200\342\224\200 x.c\n"
    "\342\224\202\302\240\302\240 \342\224\224\342\224\200\342\224\200 y\n"
    "\342\224\234\342\224\200\342\224\200 b.txt\n"
    "\342\224\234\342\224\200\342\224\200 c\n"
    "\342\224\202\302\240\302\240 \342\224\224\342\224\200\342\224\200 z1\n"
    "\342\224\224\342\224\200\342\224\200 d\n"
    "\n"
    "5 directories, 7 files\n",
    /* sizes_dirs_all */
    "[       4096]  .\n"
    "|-- [       4096]  .git\n"
    "|-- [       4096]  a\n"
    "|   `-- [       4096]  sub\n"
    "|       `-- [        512]  more\n"
    "|-- [       4096]  c\n"
    "`-- [         64]  d\n"
    "\n"
    "6 directories\n",
};

static const char two_roots[] = "a\n"
                                "|-- sub\n"
                                "|   |-- deep.txt\n"
                                "|   `-- more\n"
                                "|       `-- end\n"
                                "|-- x.c\n"
                                "`-- y\n"
                                "c\n"
                                "`-- z1\n"
                                "\n"
                                "2 directories, 5 files\n";

int main(void)
{
    const struct tv_options cases[] = {
        {0},
        {.all = true},
        {.directories = true},
        {.sizes = true},
        {.depth = 1},
        {.depth = 2, .all = true},
        {.directories = true, .depth = 1},
        {.utf8 = true},
        {.sizes = true, .directories = true, .all = true},
    };
    const char *const names[] = {"plain",  "all",         "dirs", "sizes",         "level1",
                                 "level2", "dirs_level1", "utf8", "sizes_dirs_all"};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) { expect(names[i], cases[i], ".", expected[i]); }

    /* Several roots share one report; a file root is printed and counted. */
    struct store s = {tree_nodes, sizeof(tree_nodes) / sizeof(tree_nodes[0]), 0, 0};
    const char *const roots[] = {"a", "c"};
    check("two roots", run(&s, (struct tv_options){0}, roots, 2) == TV_OK && !strcmp(output, two_roots));
    expect("file root", (struct tv_options){0}, "b.txt", "b.txt\n\n0 directories, 1 file\n");
    expect(
        "file root size", (struct tv_options){.sizes = true}, "./b.txt",
        "[          5]  ./b.txt\n\n0 directories, 1 file\n");
    expect(
        "missing root", (struct tv_options){0}, "nothere", "nothere  [error opening dir]\n\n0 directories, 0 files\n");
    check("missing root counted", tree.counts.errors == 1);
    expect("trailing slash", (struct tv_options){0}, "c/", "c/\n`-- z1\n\n0 directories, 1 file\n");
    expect(
        "one directory", (struct tv_options){.depth = 1, .directories = true}, "a/sub",
        "a/sub\n`-- more\n\n1 directory\n");

    /* A directory that cannot be read, as tree prints it; its children and
     * the rest of the tree still follow. */
    struct node broken[sizeof(tree_nodes) / sizeof(tree_nodes[0])];
    memcpy(broken, tree_nodes, sizeof(broken));
    for (unsigned i = 0; i < sizeof(broken) / sizeof(broken[0]); ++i) {
        broken[i].unreadable = !strcmp(broken[i].path, "a/sub");
    }
    s = (struct store){broken, sizeof(broken) / sizeof(broken[0]), 0, 0};
    const char *const dot = ".";
    const char broken_text[] = ".\n"
                               "|-- Zed\n"
                               "|-- a\n"
                               "|   |-- sub  [error opening dir]\n"
                               "|   |-- x.c\n"
                               "|   `-- y\n"
                               "|-- b.txt\n"
                               "|-- c\n"
                               "|   `-- z1\n"
                               "`-- d\n"
                               "\n"
                               "4 directories, 5 files\n";
    check("unreadable directory", run(&s, (struct tv_options){0}, &dot, 1) == TV_OK && !strcmp(output, broken_text));
    check("unreadable counted", tree.counts.errors == 1);
    /* A directory past the depth limit is not opened, so it cannot fail. */
    check(
        "unreadable past the limit",
        run(&s, (struct tv_options){.depth = 2}, &dot, 1) == TV_OK && tree.counts.errors == 0);

    /* Wide sizes are not cut. */
    const struct node big[] = {{"", true, false, 0}, {"huge", false, false, 123456789012345ull}};
    s = (struct store){big, 2, 0, 0};
    check(
        "wide size",
        run(&s, (struct tv_options){.sizes = true}, &dot, 1) == TV_OK &&
            !strcmp(output, "[          0]  .\n`-- [123456789012345]  huge\n\n0 directories, 1 file\n"));

    /* Limits: one directory with more entries than the pool, and a path
     * longer than TV_PATH_BYTES. */
    const struct node wide[] = {{"", true, false, 0}, {"many", true, false, 0}};
    s = (struct store){wide, 2, TV_ENTRIES, 0};
    check("pool full", run(&s, (struct tv_options){0}, &dot, 1) == TV_LIMIT);
    s = (struct store){wide, 2, TV_ENTRIES - 1, 0};
    check(
        "pool exactly full",
        run(&s, (struct tv_options){0}, &dot, 1) == TV_OK && strstr(output, "    |-- f00000\n") &&
            strstr(output, "    `-- f02046\n") && tree.counts.files == TV_ENTRIES - 1);
    static struct node deep[40];
    static char deep_paths[40][256];
    deep[0] = (struct node){"", true, false, 0};
    for (unsigned i = 1; i < 40; ++i) {
        snprintf(deep_paths[i], sizeof(deep_paths[i]), "%s%sdirectory%02u", deep_paths[i - 1], i > 1 ? "/" : "", i);
        deep[i] = (struct node){deep_paths[i], true, false, 0};
    }
    s = (struct store){deep, 40, 0, 0};
    check("path too long", run(&s, (struct tv_options){0}, &dot, 1) == TV_LIMIT);
    check(
        "path limited by depth",
        run(&s, (struct tv_options){.depth = 20}, &dot, 1) == TV_OK && tree.counts.directories == 20);

    /* A failing writer stops the walk. */
    s = (struct store){tree_nodes, sizeof(tree_nodes) / sizeof(tree_nodes[0]), 0, 0};
    write_limit = 40;
    check("write failure", run(&s, (struct tv_options){0}, &dot, 1) == TV_WRITE);
    write_limit = sizeof(output);

    printf("%u of %u tree cases passed\n", total - failed, total);
    return failed != 0;
}
