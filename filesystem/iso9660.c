#include "iso9660.h"
#include "crypto.h"
#include <string.h>

static size_t name_length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

enum { ISO_BLOCK = 2048 };
static uint32_t le(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t be(const unsigned char *p)
{ return p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24; }
static bool both(const unsigned char *p, uint32_t *n)
{
    *n = le(p);
    return *n == be(p + 4);
}
static enum fs_result read_bytes(const struct iso_volume *v, uint64_t at, void *out, size_t bytes)
{
    if (!v->read || at > v->bytes || bytes > v->bytes - at) { return FS_CORRUPT; }
    return v->read(v->context, at, out, bytes);
}
static bool append(char *out, size_t cap, const unsigned char *part, size_t bytes)
{
    size_t at = name_length(out);
    if (!bytes || bytes >= cap - at) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        if (part[i] < 32 || part[i] == '/' || part[i] == 127) { return false; }
    }
    memcpy(out + at, part, bytes);
    out[at + bytes] = 0;
    return true;
}
struct susp_record {
    struct iso_node *node;
    unsigned depth;
    bool named, name_more, has_link, link_more, component_more;
    uint32_t relocated;
};
static bool symlink_parts(struct susp_record *state, const unsigned char *p, unsigned n)
{
    char *out = state->node->link;
    if (n < 5 || p[4] > 1 || (state->has_link && !state->link_more)) { return false; }
    state->has_link = true;
    state->link_more = p[4] != 0;
    for (unsigned at = 5; at < n;) {
        if (n - at < 2) { return false; }
        unsigned flags = p[at++], bytes = p[at++];
        if (bytes > n - at || flags > 8 || (state->component_more && (flags & ~1u))) { return false; }
        size_t used = name_length(out);
        if (flags == 8) {
            if (used || bytes) { return false; }
            memcpy(out, "/", 2);
        } else {
            if (used && out[used - 1] != '/' && !state->component_more) {
                if (used + 1 >= RAMFS_PATH_MAX) { return false; }
                out[used] = '/';
                out[used + 1] = 0;
            }
            if (flags == 2 || flags == 4) {
                if (bytes || !append(out, RAMFS_PATH_MAX, (const unsigned char *)"..", flags == 2 ? 1 : 2)) {
                    return false;
                }
            } else if (flags > 1 || !append(out, RAMFS_PATH_MAX, p + at, bytes)) {
                return false;
            }
        }
        state->component_more = (flags & 1) != 0;
        at += bytes;
    }
    return true;
}
static bool susp(const struct iso_volume *v, uint64_t offset, unsigned bytes, struct susp_record *state)
{
    uint64_t next = 0;
    uint32_t next_bytes = 0;
    while (bytes >= 4) {
        unsigned char record[255];
        if (read_bytes(v, offset, record, 4) != FS_OK) { return false; }
        unsigned n = record[2];
        if (!n && !record[0] && !record[1]) { break; }
        if (n < 4 || n > bytes || read_bytes(v, offset, record, n) != FS_OK) { return false; }
        if (record[3] == 1) {
            if (crypto_equal(record, "ST", 2)) { break; }
            if (crypto_equal(record, "NM", 2)) {
                if (n < 5 || record[4] > 1 || (state->named && !state->name_more)) { return false; }
                if (!state->named) { state->node->name[0] = 0; }
                state->named = true;
                state->name_more = record[4] != 0;
                if (!append(state->node->name, sizeof(state->node->name), record + 5, n - 5)) {
                    state->node->hidden = true;
                }
            } else if (crypto_equal(record, "SL", 2)) {
                if (!symlink_parts(state, record, n)) { return false; }
            } else if (crypto_equal(record, "RE", 2)) {
                state->node->hidden = true;
            } else if (crypto_equal(record, "CL", 2)) {
                if (n != 12 || !both(record + 4, &state->relocated) || !state->relocated) { return false; }
            } else if (crypto_equal(record, "CE", 2)) {
                uint32_t block, within;
                if (n != 28 || next_bytes || !both(record + 4, &block) || !both(record + 12, &within) ||
                    !both(record + 20, &next_bytes) || within >= ISO_BLOCK || !next_bytes || next_bytes > 4096) {
                    return false;
                }
                next = (uint64_t)block * ISO_BLOCK + within;
            }
        }
        bytes -= n;
        offset += n;
    }
    if (!next_bytes) { return true; }
    return ++state->depth <= 4 && susp(v, next, next_bytes, state);
}

static bool extent(const struct iso_volume *v, const unsigned char *p, struct iso_node *node)
{
    uint32_t block;
    if (!both(p + 2, &block) || !both(p + 10, &node->bytes) || block > UINT32_MAX - p[1]) { return false; }
    node->block = block + p[1];
    uint64_t start = (uint64_t)node->block * ISO_BLOCK;
    return start <= v->bytes && node->bytes <= v->bytes - start;
}
static enum fs_result
next_record(const struct iso_volume *v, const struct iso_node *dir, uint32_t *cursor, struct iso_node *node)
{
    while (*cursor < dir->bytes) {
        unsigned char rec[255];
        uint64_t offset = (uint64_t)dir->block * ISO_BLOCK + *cursor;
        enum fs_result r = read_bytes(v, offset, rec, 1);
        if (r != FS_OK) { return r; }
        unsigned left = ISO_BLOCK - (*cursor % ISO_BLOCK), n = rec[0];
        if (!n) {
            if (left >= dir->bytes - *cursor) { break; }
            *cursor += left;
            continue;
        }
        if (n < 34 || n > left || n > dir->bytes - *cursor) { return FS_CORRUPT; }
        r = read_bytes(v, offset, rec, n);
        if (r != FS_OK) { return r; }
        *cursor += n;
        unsigned id = rec[32];
        if (!id || id > n - 33) { return FS_CORRUPT; }
        if ((id == 1 && rec[33] <= 1) || (rec[25] & 0x84) || rec[26] || rec[27]) { continue; }
        *node = (struct iso_node){.directory = (rec[25] & 2) != 0};
        if (!extent(v, rec, node)) { return FS_CORRUPT; }
        unsigned end = 0;
        while (end < id && rec[33 + end] != ';') { ++end; }
        if (end && rec[32 + end] == '.') { --end; }
        bool plain = append(node->name, sizeof(node->name), rec + 33, end);
        unsigned system = 33 + id + !(id & 1) + v->susp_skip;
        struct susp_record state = {.node = node};
        if (v->susp && system < n) {
            if (!susp(v, offset + system, n - system, &state) || state.component_more || state.link_more ||
                state.name_more) {
                return FS_CORRUPT;
            }
        }
        if (node->hidden || (!state.named && !plain) ||
            (node->name[0] == '.' && (!node->name[1] || (node->name[1] == '.' && !node->name[2])))) {
            continue;
        }
        if (state.relocated) {
            unsigned char relocated[34];
            if (read_bytes(v, (uint64_t)state.relocated * ISO_BLOCK, relocated, sizeof(relocated)) != FS_OK ||
                relocated[0] < 34 || relocated[32] != 1 || relocated[33] != 0 || !(relocated[25] & 2) ||
                !extent(v, relocated, node)) {
                return FS_CORRUPT;
            }
            node->directory = true;
        }
        return FS_OK;
    }
    return FS_NOT_FOUND;
}

enum fs_result iso_mount(
    struct iso_volume *out, uint64_t bytes, enum fs_result (*read)(void *, uint64_t, void *, size_t), void *context)
{
    if (!out || !read) { return FS_BAD_ARGUMENT; }
    struct iso_volume v = {.read = read, .context = context, .bytes = bytes};
    unsigned char desc[190];
    for (unsigned i = 16; i < 64; ++i) {
        enum fs_result r = read_bytes(&v, (uint64_t)i * ISO_BLOCK, desc, sizeof(desc));
        if (r != FS_OK) { return r; }
        if (!crypto_equal(desc + 1, "CD001", 5) || desc[6] != 1 || desc[0] == 255) { return FS_CORRUPT; }
        if (desc[0] != 1) { continue; }
        uint32_t blocks;
        if (!both(desc + 80, &blocks) || blocks <= i || (uint64_t)blocks * ISO_BLOCK > bytes ||
            !crypto_equal(desc + 128, (const unsigned char[]){0, 8, 8, 0}, 4) || desc[156] != 34 || !(desc[181] & 2)) {
            return FS_CORRUPT;
        }
        v.bytes = (uint64_t)blocks * ISO_BLOCK;
        v.root.directory = true;
        if (!extent(&v, desc + 156, &v.root) || v.root.bytes < 34) { return FS_CORRUPT; }
        unsigned char dot[255];
        r = read_bytes(&v, (uint64_t)v.root.block * ISO_BLOCK, dot, 1);
        if (r != FS_OK || dot[0] < 34 || dot[0] > v.root.bytes) { return FS_CORRUPT; }
        r = read_bytes(&v, (uint64_t)v.root.block * ISO_BLOCK, dot, dot[0]);
        if (r != FS_OK || dot[32] != 1 || dot[33] != 0) { return FS_CORRUPT; }
        if (dot[0] >= 41 && crypto_equal(dot + 34, (const unsigned char[]){'S', 'P', 7, 1, 0xbe, 0xef}, 6)) {
            v.susp = true;
            v.susp_skip = dot[40];
        }
        *out = v;
        return FS_OK;
    }
    return FS_UNSUPPORTED;
}
static unsigned lower(unsigned ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
static bool component(const char *name, const char *path, size_t size, bool fold)
{
    size_t n = name_length(name);
    if (n != size) { return false; }
    for (size_t i = 0; i < n; ++i) {
        unsigned a = (unsigned char)name[i], b = (unsigned char)path[i];
        if (a != b && (!fold || lower(a) != lower(b))) { return false; }
    }
    return true;
}
enum fs_result iso_lookup(const struct iso_volume *v, const char *path, struct iso_node *out)
{
    if (!v || !path || !out || !v->read) { return FS_BAD_ARGUMENT; }
    *out = v->root;
    while (*path) {
        if (*path == '/') {
            ++path;
            continue;
        }
        if (!out->directory) { return FS_NOT_DIR; }
        size_t n = 0;
        while (path[n] && path[n] != '/') { ++n; }
        struct iso_node parent = *out;
        uint32_t at = 0;
        enum fs_result r;
        do {
            r = next_record(v, &parent, &at, out);
        } while (r == FS_OK && !component(out->name, path, n, !v->susp));
        if (r != FS_OK) { return r; }
        path += n;
    }
    return FS_OK;
}
enum fs_result iso_list(const struct iso_volume *v, const char *path, ramfs_emit emit, void *context)
{
    struct iso_node node;
    enum fs_result r = iso_lookup(v, path, &node);
    if (r != FS_OK) { return r; }
    if (!node.directory) {
        emit(node.name, false, node.bytes, context);
        return FS_OK;
    }
    struct iso_node item;
    uint32_t at = 0;
    while ((r = next_record(v, &node, &at, &item)) == FS_OK) { emit(item.name, item.directory, item.bytes, context); }
    return r == FS_NOT_FOUND ? FS_OK : r;
}
enum fs_result iso_read(
    const struct iso_volume *v, const struct iso_node *node, uint64_t offset, void *out, size_t capacity,
    size_t *actual)
{
    *actual = 0;
    if (node->directory) { return FS_IS_DIR; }
    if (node->link[0]) { return FS_UNSUPPORTED; }
    if (offset >= node->bytes || !capacity) { return FS_OK; }
    if (capacity > node->bytes - offset) { capacity = (size_t)(node->bytes - offset); }
    enum fs_result r = read_bytes(v, (uint64_t)node->block * ISO_BLOCK + offset, out, capacity);
    if (r == FS_OK) { *actual = capacity; }
    return r;
}
