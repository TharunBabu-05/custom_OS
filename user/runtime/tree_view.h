#ifndef OUROS_TREE_VIEW_H
#define OUROS_TREE_VIEW_H
/* The layout of the Unix tree command (task 708), fed by an abstract
 * directory source so host tests can use an in-memory tree. Entries are
 * sorted by name in byte order, as tree sorts in the C locale. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { TV_NAME_BYTES = 32, TV_PATH_BYTES = 256, TV_ENTRIES = 2048, TV_DEPTH = 128, TV_LISTED = 65536 };

struct tv_entry {
    uint64_t bytes;
    bool directory;
    char name[TV_NAME_BYTES];
};

struct tv_source {
    /* Describes path: 0, or -1 if it does not exist. */
    int (*stat)(void *context, const char *path, struct tv_entry *entry);
    /* Reads the index-th entry (from 0) of the directory at path, in any
     * order: 1 with *entry filled, 0 past the last one, -1 on an error. */
    int (*list)(void *context, const char *path, unsigned index, struct tv_entry *entry);
    bool (*write)(void *context, const char *data, size_t bytes);
    void *context;
};

struct tv_options {
    unsigned depth; /* -L: levels shown below each root; 0 shows all */
    bool all; /* -a: also names that start with '.' */
    bool directories; /* -d: directories only */
    bool sizes; /* -s: "[%11llu]  " before each name */
    bool utf8; /* box-drawing lines instead of tree's ASCII ones */
};

struct tv_counts {
    unsigned long directories, files, errors;
};

enum tv_result { TV_OK, TV_WRITE, TV_LIMIT };

struct tv_tree {
    struct tv_options options;
    struct tv_source source;
    struct tv_counts counts;
    unsigned used;
    size_t length;
    char path[TV_PATH_BYTES];
    bool more[TV_DEPTH];
    struct tv_entry pool[TV_ENTRIES];
};

void tv_init(struct tv_tree *, const struct tv_options *, const struct tv_source *);
/* Prints root as given and everything below it, adding to the counts
 * (the roots themselves are not counted). A root that is missing, or a
 * directory that cannot be read, gets "  [error opening dir]" after its
 * name and is counted in errors. TV_LIMIT: more than TV_ENTRIES entries
 * listed at once along one path, a path over TV_PATH_BYTES, or a
 * directory with more than TV_LISTED entries. */
enum tv_result tv_print(struct tv_tree *, const char *root);
/* The summary: "\nN directories, M files\n", or "\nN directories\n" with
 * -d, singular for a count of one. */
bool tv_report(struct tv_tree *);
#endif
