#ifndef OUROS_JSON_PATCH_H
#define OUROS_JSON_PATCH_H
/* JSON documents as trees, with RFC 6901 pointers, RFC 6902 patches and
 * RFC 7386 merge patches (task 675). Several values share one arena. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { JP_NODES = 4096, JP_TEXT = 65536 };
enum jp_type { JP_NULL, JP_TRUE, JP_FALSE, JP_NUMBER, JP_STRING, JP_ARRAY, JP_OBJECT };
struct jp_node {
    uint8_t type;
    uint32_t key, key_len, text, text_len;
    int first, next; /* children of arrays and objects; -1 ends a list */
};
struct jp_doc {
    struct jp_node nodes[JP_NODES];
    unsigned count;
    char text[JP_TEXT];
    size_t used;
    char error[80];
};
typedef bool (*jp_write)(void *context, const void *data, size_t bytes);

void jp_init(struct jp_doc *);
/* Parses one JSON value into the arena: its node, or -1 (error set). */
int jp_parse(struct jp_doc *, const char *json, size_t bytes);
/* The node a pointer names, or -1. */
int jp_resolve(const struct jp_doc *, int root, const char *pointer, size_t bytes);
/* Applies an RFC 6902 patch (an array of operations) to *root. On an error
 * *root is unchanged, as the RFC requires, and the error is set. */
bool jp_patch(struct jp_doc *, int *root, int patch);
/* RFC 7386: returns the merged document (it may be a new node). */
int jp_merge(struct jp_doc *, int target, int patch);
bool jp_equal(const struct jp_doc *, int a, int b);
/* Compact JSON. */
bool jp_write_json(const struct jp_doc *, int node, jp_write, void *context);
#endif
