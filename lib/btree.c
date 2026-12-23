#include "btree.h"
#include "compress.h"

#include <string.h>

enum {
    NODE_HEADER = 8,
    LEAF_CAP = (BTREE_PAGE_BYTES - NODE_HEADER) / sizeof(struct btree_record),
    CHILD_BYTES = BTREE_KEY_BYTES + 4,
    BRANCH_CAP = (BTREE_PAGE_BYTES - NODE_HEADER) / CHILD_BYTES
};
static const unsigned char magic[] = {'O', 'U', 'R', 'B', 'T', 'R', 'E', 1};

static unsigned read32(const unsigned char *p)
{ return p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24; }
static void write32(unsigned char *p, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(value >> (i * 8)); }
}

static unsigned lower_bound(const struct btree_data *tree, const char *key)
{
    unsigned lo = 0, hi = tree->count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (strcmp(tree->records[mid].key, key) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

const char *btree_get(const struct btree_data *tree, const char *key)
{
    unsigned at = lower_bound(tree, key);
    return at < tree->count && !strcmp(tree->records[at].key, key) ? tree->records[at].value : NULL;
}

bool btree_put(struct btree_data *tree, const char *key, const char *value)
{
    size_t keys = strlen(key), values = strlen(value);
    if (!keys || keys >= BTREE_KEY_BYTES || values >= BTREE_VALUE_BYTES) { return false; }
    struct btree_record record = {0};
    memcpy(record.key, key, keys);
    memcpy(record.value, value, values);
    unsigned at = lower_bound(tree, key);
    if (at == tree->count || strcmp(tree->records[at].key, key)) {
        if (tree->count == BTREE_RECORDS) { return false; }
        memmove(tree->records + at + 1, tree->records + at, (tree->count - at) * sizeof(*tree->records));
        ++tree->count;
    }
    tree->records[at] = record;
    return true;
}

bool btree_delete(struct btree_data *tree, const char *key)
{
    unsigned at = lower_bound(tree, key);
    if (at == tree->count || strcmp(tree->records[at].key, key)) { return false; }
    --tree->count;
    memmove(tree->records + at, tree->records + at + 1, (tree->count - at) * sizeof(*tree->records));
    return true;
}

static unsigned groups(unsigned count, unsigned cap) { return (count + cap - 1) / cap; }
static unsigned minimum(unsigned a, unsigned b) { return a < b ? a : b; }
static unsigned group_start(unsigned total, unsigned partitions, unsigned index)
{ return index * (total / partitions) + minimum(index, total % partitions); }
static size_t tree_pages(unsigned leaves)
{
    size_t total = 1 + leaves;
    while (leaves > 1) {
        leaves = groups(leaves, BRANCH_CAP);
        total += leaves;
    }
    return total;
}
static unsigned char *page(void *image, unsigned index)
{ return (unsigned char *)image + (size_t)index * BTREE_PAGE_BYTES; }
static const unsigned char *const_page(const void *image, unsigned index)
{ return (const unsigned char *)image + (size_t)index * BTREE_PAGE_BYTES; }

size_t btree_encode(const struct btree_data *tree, void *image, size_t capacity)
{
    if (tree->count > BTREE_RECORDS || !tree->generation) { return 0; }
    unsigned leaves = groups(tree->count, LEAF_CAP);
    if (!leaves) { leaves = 1; }
    size_t pages = tree_pages(leaves), size = pages * BTREE_PAGE_BYTES;
    if (size > capacity) { return 0; }
    unsigned char *raw = image;
    memset(raw, 0, size);
    memcpy(raw, magic, sizeof(magic));
    write32(raw + 8, (unsigned)tree->generation);
    write32(raw + 12, (unsigned)(tree->generation >> 32));
    write32(raw + 16, tree->count);
    write32(raw + 20, (unsigned)pages - 1);
    for (unsigned i = 0; i < leaves; ++i) {
        unsigned first = group_start(tree->count, leaves, i);
        unsigned count = group_start(tree->count, leaves, i + 1) - first;
        unsigned char *p = page(image, i + 1);
        write32(p, count);
        write32(p + 4, i + 1 < leaves ? i + 2 : 0);
        memcpy(p + NODE_HEADER, tree->records + first, count * sizeof(*tree->records));
    }
    unsigned child_start = 1, count = leaves, next = leaves + 1;
    while (count > 1) {
        unsigned parent_start = next, parents = groups(count, BRANCH_CAP);
        for (unsigned i = 0; i < parents; ++i) {
            unsigned first = group_start(count, parents, i);
            unsigned children = group_start(count, parents, i + 1) - first;
            unsigned char *p = page(image, next++);
            write32(p, children);
            write32(p + 4, 1);
            for (unsigned j = 0; j < children; ++j) {
                unsigned child = child_start + first + j;
                const unsigned char *q = const_page(image, child);
                unsigned char *slot = p + NODE_HEADER + j * CHILD_BYTES;
                memcpy(slot, q + NODE_HEADER, BTREE_KEY_BYTES);
                write32(slot + BTREE_KEY_BYTES, child);
            }
        }
        child_start = parent_start;
        count = parents;
    }
    write32(raw + 24, compression_crc32(raw + BTREE_PAGE_BYTES, size - BTREE_PAGE_BYTES));
    write32(raw + 28, compression_crc32(raw, 28));
    return size;
}

bool btree_decode(const void *image, size_t bytes, struct btree_data *out)
{
    if (bytes < 2 * BTREE_PAGE_BYTES || bytes > BTREE_IMAGE_BYTES || bytes % BTREE_PAGE_BYTES) { return false; }
    const unsigned char *raw = image;
    uint64_t generation = read32(raw + 8) | (uint64_t)read32(raw + 12) << 32;
    unsigned count = read32(raw + 16);
    if (memcmp(raw, magic, sizeof(magic)) || !generation || count > BTREE_RECORDS ||
        read32(raw + 28) != compression_crc32(raw, 28) ||
        read32(raw + 24) != compression_crc32(raw + BTREE_PAGE_BYTES, bytes - BTREE_PAGE_BYTES)) {
        return false;
    }
    unsigned leaves = groups(count, LEAF_CAP);
    if (!leaves) { leaves = 1; }
    unsigned pages = (unsigned)tree_pages(leaves);
    if (bytes != (size_t)pages * BTREE_PAGE_BYTES || read32(raw + 20) != pages - 1) { return false; }
    const char *prior = NULL;
    for (unsigned i = 0; i < leaves; ++i) {
        const unsigned char *p = const_page(image, i + 1);
        unsigned n = group_start(count, leaves, i + 1) - group_start(count, leaves, i);
        if (read32(p) != n || read32(p + 4) != (i + 1 < leaves ? i + 2 : 0)) { return false; }
        for (unsigned j = 0; j < n; ++j) {
            const char *key = (const char *)p + NODE_HEADER + j * sizeof(struct btree_record);
            if (!*key || !memchr(key, 0, BTREE_KEY_BYTES) || !memchr(key + BTREE_KEY_BYTES, 0, BTREE_VALUE_BYTES) ||
                (prior && strcmp(prior, key) >= 0)) {
                return false;
            }
            prior = key;
        }
    }
    unsigned child_start = 1, children = leaves, next = leaves + 1;
    while (children > 1) {
        unsigned parent_start = next, parents = groups(children, BRANCH_CAP);
        for (unsigned i = 0; i < parents; ++i) {
            unsigned first = group_start(children, parents, i);
            unsigned n = group_start(children, parents, i + 1) - first;
            const unsigned char *p = const_page(image, next++);
            if (read32(p) != n || read32(p + 4) != 1) { return false; }
            for (unsigned j = 0; j < n; ++j) {
                const unsigned char *entry = p + NODE_HEADER + j * CHILD_BYTES;
                unsigned child = child_start + first + j;
                if (read32(entry + BTREE_KEY_BYTES) != child ||
                    memcmp(entry, const_page(image, child) + NODE_HEADER, BTREE_KEY_BYTES)) {
                    return false;
                }
            }
        }
        child_start = parent_start;
        children = parents;
    }
    if (out) {
        out->generation = generation;
        out->count = count;
        for (unsigned i = 0; i < leaves; ++i) {
            unsigned first = group_start(count, leaves, i);
            unsigned n = group_start(count, leaves, i + 1) - first;
            memcpy(out->records + first, const_page(image, i + 1) + NODE_HEADER, n * sizeof(*out->records));
        }
    }
    return true;
}

const char *btree_search(const void *image, const char *key)
{
    unsigned leaves = groups(read32((const unsigned char *)image + 16), LEAF_CAP);
    unsigned index = read32((const unsigned char *)image + 20);
    while (index > leaves && index > 1) {
        const unsigned char *p = const_page(image, index);
        unsigned lo = 0, hi = read32(p);
        while (lo + 1 < hi) {
            unsigned mid = lo + (hi - lo) / 2;
            if (strcmp((const char *)p + NODE_HEADER + mid * CHILD_BYTES, key) <= 0) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        index = read32(p + NODE_HEADER + lo * CHILD_BYTES + BTREE_KEY_BYTES);
    }
    const unsigned char *p = const_page(image, index);
    unsigned lo = 0, hi = read32(p);
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        const char *slot = (const char *)p + NODE_HEADER + mid * sizeof(struct btree_record);
        int cmp = strcmp(slot, key);
        if (!cmp) { return slot + BTREE_KEY_BYTES; }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}
