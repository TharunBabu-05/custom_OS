#ifndef OS_BTREE_H
#define OS_BTREE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BTREE_KEY_BYTES = 24,
    BTREE_VALUE_BYTES = 72,
    BTREE_RECORDS = 256,
    BTREE_PAGE_BYTES = 512,
    BTREE_IMAGE_BYTES = 32768
};
struct btree_record {
    char key[BTREE_KEY_BYTES], value[BTREE_VALUE_BYTES];
};
struct btree_data {
    uint64_t generation;
    unsigned count;
    struct btree_record records[BTREE_RECORDS];
};
bool btree_put(struct btree_data *, const char *key, const char *value);
bool btree_delete(struct btree_data *, const char *key);
const char *btree_get(const struct btree_data *, const char *key);
size_t btree_encode(const struct btree_data *, void *image, size_t capacity);
bool btree_decode(const void *image, size_t bytes, struct btree_data *out);
/* The immutable image must first pass btree_decode(). */
const char *btree_search(const void *image, const char *key);
#endif
