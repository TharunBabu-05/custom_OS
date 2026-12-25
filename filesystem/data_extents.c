#include "data_extents.h"
#include "heap.h"
#include "memory.h"
#include "persist.h"
#include "sha256.h"
#include <string.h>

enum {
    SECTOR_BYTES = 512,
    EXTENT_BLOCK = 4096,
    SECTORS_PER_BLOCK = 8,
    SECTORS_PER_GIB = 2097152,
    INDEX_LIMIT = 2 * 1024 * 1024,
    RECORD_BYTES = 48,
    RUN_BYTES = 12,
    PATH_LIMIT = RAMFS_PATH_MAX - 7,
    META_FLAG = 0x8000,
    OWNER_FLAG = 0x4000,
    META_BYTES = 28,
    OWNER_BYTES = 8,
    KIND_FILE = 1,
    KIND_DIR = 2,
    KIND_LINK = 3
};
static unsigned create_mask, current_uid, current_gid;
static uint64_t edit_time;
void data_extents_file_defaults(unsigned mask, uint64_t timestamp)
{
    create_mask = mask & 0777;
    edit_time = timestamp;
}
/* Supplementary groups of the current identity (task 549). */
static unsigned current_groups[DATA_GROUPS_MAX], current_group_count;
void data_extents_identity(unsigned uid, unsigned gid)
{
    current_uid = uid;
    current_gid = gid;
    current_group_count = 0;
}
void data_extents_identity_groups(const unsigned *groups, unsigned count)
{
    current_group_count = count < DATA_GROUPS_MAX ? count : DATA_GROUPS_MAX;
    for (unsigned i = 0; i < current_group_count; ++i) { current_groups[i] = groups[i]; }
}
static bool group_member(unsigned gid)
{
    if (gid == current_gid) { return true; }
    for (unsigned i = 0; i < current_group_count; ++i) {
        if (current_groups[i] == gid) { return true; }
    }
    return false;
}
struct checkpoint {
    struct data_extent_slot status;
    uint64_t used;
    uint32_t bytes, nodes;
    unsigned char digest[32];
};
static uint16_t u16(const unsigned char *p) { return (uint16_t)(p[0] + ((unsigned)p[1] << 8)); }
static uint32_t u32(const unsigned char *p) { return u16(p) | ((uint32_t)u16(p + 2) << 16); }
static uint64_t u64(const unsigned char *p) { return u32(p) | ((uint64_t)u32(p + 4) << 32); }
static void put16(unsigned char *p, unsigned n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}
static void put32(unsigned char *p, uint32_t n)
{
    put16(p, n);
    put16(p + 2, n >> 16);
}
static void put64(unsigned char *p, uint64_t n)
{
    put32(p, (uint32_t)n);
    put32(p + 4, (uint32_t)(n >> 32));
}
static bool zeros(const unsigned char *p, size_t bytes)
{
    while (bytes--) {
        if (*p++) { return false; }
    }
    return true;
}
static bool equal(const unsigned char *a, const void *b, size_t bytes)
{
    const unsigned char *other = b;
    while (bytes--) {
        if (*a++ != *other++) { return false; }
    }
    return true;
}
static void hash_bytes(const void *bytes, size_t size, unsigned char digest[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, bytes, size);
    sha256_final(&hash, digest);
}
static bool digest_ok(const void *bytes, size_t size, const unsigned char expected[32])
{
    unsigned char digest[32];
    hash_bytes(bytes, size, digest);
    return equal(digest, expected, sizeof(digest));
}
static uint64_t slot_block(const struct data_extents *v, unsigned slot) { return 2 + (uint64_t)slot * v->slot_blocks; }

/* Verification uses uncached reads. The partition bounds also cover every
 * batched request, including on transports that lack their own end check. */
static enum fs_result sectors(const struct data_extents *v, uint64_t first, unsigned count, unsigned char *out)
{
    if (first >= v->sectors || count > v->sectors - first) { return FS_CORRUPT; }
    while (count) {
        unsigned batch = count < BLOCK_BATCH_SECTORS ? count : BLOCK_BATCH_SECTORS;
        enum block_result r;
        if (batch > 1 && v->disk.read_batch) {
            if (v->disk.check_media && v->disk.check_media(v->disk.context) != BLOCK_OK) { return FS_IO; }
            r = v->disk.read_batch(v->disk.context, v->start + first, out, batch);
        } else {
            batch = 1;
            r = block_read(&v->disk, v->start + first, out);
        }
        if (r != BLOCK_OK) { return FS_IO; }
        first += batch;
        out += batch * SECTOR_BYTES;
        count -= batch;
    }
    return FS_OK;
}
static bool valid_super(const struct data_extents *v, const unsigned char *p)
{
    return equal(p, "OUROSE06", 8) && u32(p + 8) == EXTENT_BLOCK && u32(p + 12) == DATA_EXTENT_SLOTS &&
        u64(p + 16) == v->sectors / SECTORS_PER_BLOCK && u32(p + 24) == v->slot_blocks &&
        u32(p + 28) == v->bitmap_bytes && u64(p + 32) == v->first_block && zeros(p + 40, 24) &&
        digest_ok(p, 64, p + 64) && zeros(p + 96, EXTENT_BLOCK - 96);
}
static enum fs_result superblocks(const struct data_extents *v, unsigned *valid)
{
    unsigned char p[EXTENT_BLOCK];
    *valid = 0;
    for (unsigned i = 0; i < 2; ++i) {
        enum fs_result r = sectors(v, i * SECTORS_PER_BLOCK, SECTORS_PER_BLOCK, p);
        if (r != FS_OK) { return r; }
        if (valid_super(v, p)) { *valid |= 1u << i; }
    }
    /* Previous formats can also occupy a large type-DA partition. */
    if (!*valid) {
        enum fs_result r = sectors(v, 0, 1, p);
        if (r != FS_OK) { return r; }
        return equal(p, "OUROSDAT", 8) ? FS_UNSUPPORTED : FS_CORRUPT;
    }
    return FS_OK;
}
static enum fs_result read_checkpoint(const struct data_extents *v, unsigned slot, struct checkpoint *c)
{
    unsigned char p[EXTENT_BLOCK];
    enum fs_result r = sectors(v, slot_block(v, slot) * SECTORS_PER_BLOCK, SECTORS_PER_BLOCK, p);
    if (r != FS_OK) { return r; }
    if (zeros(p, sizeof(p))) { return FS_OK; }
    c->status.state = DATA_EXTENT_INVALID;
    uint64_t generation = u64(p + 8);
    uint32_t bytes = u32(p + 16), nodes = u32(p + 20);
    uint64_t used = u64(p + 24);
    if (!equal(p, "OUROSX06", 8) || !generation || generation > INT64_MAX ||
        (generation - 1) % DATA_EXTENT_SLOTS != slot || bytes < v->bitmap_bytes ||
        bytes - v->bitmap_bytes > INDEX_LIMIT || nodes > DATA_EXTENT_NODES ||
        used > v->sectors / SECTORS_PER_BLOCK - v->first_block || !digest_ok(p, 64, p + 64) ||
        !zeros(p + 96, sizeof(p) - 96)) {
        return FS_OK;
    }
    c->status.generation = generation;
    c->bytes = bytes;
    c->nodes = nodes;
    c->used = used;
    memcpy(c->digest, p + 32, sizeof(c->digest));
    return FS_OK;
}

static unsigned entry_kind(const unsigned char *p) { return u16(p + 2) & ~(META_FLAG | OWNER_FLAG); }
static bool directory(const unsigned char *p) { return entry_kind(p) == KIND_DIR; }
static unsigned header_bytes(const unsigned char *p)
{
    unsigned flags = u16(p + 2);
    return RECORD_BYTES + (flags & META_FLAG ? META_BYTES : 0) + (flags & OWNER_FLAG ? OWNER_BYTES : 0);
}
static uint64_t inode_number(const unsigned char *p) { return p && (u16(p + 2) & META_FLAG) ? u64(p + 48) : 0; }
static unsigned entry_mode(const unsigned char *p)
{ return header_bytes(p) > RECORD_BYTES ? u16(p + 72) : directory(p) ? 0777 : 0666; }
static unsigned entry_uid(const unsigned char *p) { return u16(p + 2) & OWNER_FLAG ? u32(p + 76) : 0; }
static unsigned entry_gid(const unsigned char *p) { return u16(p + 2) & OWNER_FLAG ? u32(p + 80) : 0; }
static bool entry_allows(const unsigned char *p, unsigned bits)
{
    unsigned shift = !current_uid || current_uid == entry_uid(p) ? 0 : group_member(entry_gid(p)) ? 3 : 6;
    unsigned mask = bits >> shift;
    return (entry_mode(p) & mask) == mask;
}
static const unsigned char *entry_path(const unsigned char *p) { return p + header_bytes(p); }
static const unsigned char *entry_runs(const unsigned char *p) { return entry_path(p) + u16(p); }
static uint32_t record_bytes(const unsigned char *entry)
{ return header_bytes(entry) + u16(entry) + RUN_BYTES * u32(entry + 4); }
static const unsigned char *find_inode(const unsigned char *index, const unsigned char *end, uint64_t inode)
{
    if (!inode) { return NULL; }
    for (const unsigned char *p = index; p < end; p += record_bytes(p)) {
        if (inode_number(p) == inode) { return p; }
    }
    return NULL;
}
static void put_metadata(
    unsigned char *p, uint64_t inode, uint64_t created, uint64_t modified, unsigned mode, unsigned uid, unsigned gid)
{
    put16(p + 2, entry_kind(p) | META_FLAG | ((uid || gid) ? OWNER_FLAG : 0));
    put64(p + 48, inode);
    put64(p + 56, created);
    put64(p + 64, modified);
    put16(p + 72, mode);
    put16(p + 74, 0);
    if (uid || gid) {
        put32(p + 76, uid);
        put32(p + 80, gid);
    }
}
static unsigned parent_length(const unsigned char *path, unsigned length)
{
    while (length && path[length - 1] != '/') { --length; }
    return length ? length - 1 : 0;
}
static bool valid_path(const unsigned char *name, unsigned length)
{
    for (unsigned at = 0, end = 0; at < length; at = end + 1) {
        end = at;
        while (end < length && name[end] != '/') {
            if (name[end] < 33 || name[end] > 126 || name[end] == '\\') { return false; }
            ++end;
        }
        unsigned n = end - at;
        if (!n || n > RAMFS_NAME_MAX || (name[at] == '.' && (n == 1 || (n == 2 && name[at + 1] == '.')))) {
            return false;
        }
    }
    return name[length - 1] != '/';
}
static unsigned search(
    const unsigned char *index, const uint32_t *entries, unsigned nodes, const unsigned char *key, unsigned length,
    bool *found)
{
    unsigned lower = 0, upper = nodes;
    *found = false;
    while (lower < upper) {
        unsigned middle = lower + (upper - lower) / 2;
        const unsigned char *p = index + entries[middle], *name = entry_path(p);
        unsigned size = u16(p), n = length < size ? length : size;
        unsigned i = 0;
        while (i < n && key[i] == name[i]) { ++i; }
        int order = i == n ? (int)length - (int)size : (int)key[i] - (int)name[i];
        if (!order) {
            *found = true;
            return middle;
        }
        if (order < 0) {
            upper = middle;
        } else {
            lower = middle + 1;
        }
    }
    return lower;
}
static bool consume_blocks(unsigned char *map, uint64_t first, uint64_t count)
{
    while (count) {
        unsigned bit = (unsigned)(first % 8), take = 8 - bit;
        if (take > count) { take = (unsigned)count; }
        unsigned mask = ((1u << take) - 1) << bit;
        unsigned char *byte = map + first / 8;
        if ((*byte & mask) != mask) { return false; }
        *byte = (unsigned char)(*byte & ~mask);
        first += take;
        count -= take;
    }
    return true;
}
static bool shared_payload(const unsigned char *index, const unsigned char *entry)
{
    unsigned runs = u32(entry + 4);
    if (!runs || entry_kind(entry) != KIND_FILE) { return false; }
    for (const unsigned char *p = index; p < entry; p += record_bytes(p)) {
        if (entry_kind(p) == KIND_FILE && equal(p + 4, entry + 4, 44) &&
            equal(entry_runs(p), entry_runs(entry), runs * RUN_BYTES)) {
            return true;
        }
    }
    return false;
}
static bool valid_index(
    const struct data_extents *v, const struct checkpoint *c, unsigned char *map, const unsigned char *index,
    uint32_t *entries)
{
    uint64_t used = 0, blocks = v->sectors / SECTORS_PER_BLOCK;
    uint32_t at = 0, bytes = c->bytes - v->bitmap_bytes;
    for (unsigned i = 0; i < c->nodes; ++i) {
        if (bytes - at < RECORD_BYTES) { return false; }
        const unsigned char *p = index + at;
        unsigned length = u16(p), kind = entry_kind(p), head = header_bytes(p);
        uint32_t runs = u32(p + 4);
        uint64_t size = u64(p + 8);
        if (!length || length > PATH_LIMIT || kind < KIND_FILE || kind > KIND_LINK || head > bytes - at ||
            length > bytes - at - head || runs > (bytes - at - head - length) / RUN_BYTES ||
            size > (uint64_t)v->sectors * SECTOR_BYTES || !valid_path(entry_path(p), length) ||
            (kind == KIND_DIR && (size || runs || !zeros(p + 16, 32))) ||
            (kind == KIND_LINK && (!size || size >= RAMFS_PATH_MAX || head == RECORD_BYTES))) {
            return false;
        }
        uint64_t inode = inode_number(p);
        if (head != RECORD_BYTES && (!inode || inode > c->status.generation || entry_mode(p) > 0777 || u16(p + 74))) {
            return false;
        }
        const unsigned char *previous = find_inode(index, p, inode);
        if (previous &&
            (kind == KIND_DIR || header_bytes(previous) != head || !equal(previous + 2, p + 2, head - 2) ||
             !equal(entry_runs(previous), entry_runs(p), runs * RUN_BYTES))) {
            return false;
        }
        bool shared = previous || shared_payload(index, p);
        const unsigned char *run = entry_runs(p);
        uint64_t need = (size + EXTENT_BLOCK - 1) / EXTENT_BLOCK;
        for (uint32_t n = 0; n < runs; ++n, run += RUN_BYTES) {
            uint64_t first = u64(run);
            unsigned count = u32(run + 8);
            if (first < v->first_block || first >= blocks || !count || count > blocks - first || count > need ||
                (!shared && !consume_blocks(map, first, count))) {
                return false;
            }
            need -= count;
            if (!shared) { used += count; }
        }
        if (need) { return false; }
        bool found;
        unsigned pos = search(index, entries, i, entry_path(p), length, &found);
        if (found) { return false; }
        for (unsigned j = i; j > pos; --j) { entries[j] = entries[j - 1]; }
        entries[pos] = at;
        at += record_bytes(p);
    }
    if (at != bytes || used != c->used || !zeros(map, v->bitmap_bytes)) { return false; }
    for (unsigned i = 0; i < c->nodes; ++i) {
        const unsigned char *p = index + entries[i];
        unsigned length = parent_length(entry_path(p), u16(p));
        if (!length) { continue; }
        bool found;
        unsigned parent = search(index, entries, c->nodes, entry_path(p), length, &found);
        if (!found || !directory(index + entries[parent])) { return false; }
    }
    return true;
}
static enum fs_result validate_file(const struct data_extents *v, const unsigned char *p)
{
    if (directory(p)) { return FS_OK; }
    unsigned char buffer[EXTENT_BLOCK];
    struct sha256 hash;
    sha256_init(&hash);
    uint64_t remaining = u64(p + 8);
    const unsigned char *run = entry_runs(p);
    for (uint32_t n = 0; n < u32(p + 4); ++n, run += RUN_BYTES) {
        uint64_t block = u64(run);
        for (unsigned b = 0; b < u32(run + 8); ++b) {
            enum fs_result r = sectors(v, (block + b) * SECTORS_PER_BLOCK, SECTORS_PER_BLOCK, buffer);
            if (r != FS_OK) { return r; }
            unsigned bytes = remaining < sizeof(buffer) ? (unsigned)remaining : sizeof(buffer);
            if (!zeros(buffer + bytes, sizeof(buffer) - bytes)) { return FS_CORRUPT; }
            sha256_update(&hash, buffer, bytes);
            remaining -= bytes;
        }
    }
    unsigned char digest[32];
    sha256_final(&hash, digest);
    return equal(digest, p + 16, sizeof(digest)) ? FS_OK : FS_CORRUPT;
}
static enum fs_result
validate_files(const struct data_extents *v, const unsigned char *index, const uint32_t *entries, unsigned nodes)
{
    for (unsigned i = 0; i < nodes; ++i) {
        enum fs_result r = validate_file(v, index + entries[i]);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}
static enum fs_result
verify(const struct data_extents *v, unsigned slot, const struct checkpoint *c, struct data_extents *mounted)
{
    unsigned pages = (c->bytes + EXTENT_BLOCK - 1) / EXTENT_BLOCK;
    uint64_t address;
    if (!page_alloc_run(pages, &address)) { return FS_NO_MEMORY; }
    unsigned char *map = (void *)(uintptr_t)address, *index = map + v->bitmap_bytes;
    uint32_t *entries = c->nodes ? kcalloc(c->nodes, sizeof(*entries)) : NULL;
    enum fs_result r = FS_NO_MEMORY;
    if (entries || !c->nodes) {
        r = sectors(
            v, (slot_block(v, slot) + 1) * SECTORS_PER_BLOCK, (c->bytes + SECTOR_BYTES - 1) / SECTOR_BYTES, map);
        if (r == FS_OK) {
            r = digest_ok(map, c->bytes, c->digest) && valid_index(v, c, map, index, entries)
                ? validate_files(v, index, entries, c->nodes)
                : FS_CORRUPT;
        }
    }
    if (r == FS_OK && mounted) {
        unsigned bitmap_pages = v->bitmap_bytes / EXTENT_BLOCK;
        mounted->index = c->nodes ? index : NULL;
        mounted->index_pages = pages - bitmap_pages;
        mounted->entries = entries;
        mounted->nodes = c->nodes;
        mounted->slot = slot;
        mounted->generation = c->status.generation;
        memcpy(mounted->digest, c->digest, sizeof(mounted->digest));
        (void)page_free_run(address, bitmap_pages);
    } else {
        (void)kfree(entries);
        (void)page_free_run(address, pages);
    }
    return r;
}

enum fs_result data_extents_mount(struct data_extents *out, const struct block_device *device)
{
    if (!out || !device) { return FS_BAD_ARGUMENT; }
    if (out->generation) { return FS_BUSY; }
    if (!device->read || !device->capacity_known || device->sectors < 2u * SECTORS_PER_GIB) { return FS_UNSUPPORTED; }
    unsigned char mbr[SECTOR_BYTES];
    struct data_extents v = {.disk = *device};
    v.disk.cached = false;
    if (block_read(&v.disk, 0, mbr) != BLOCK_OK) { return FS_IO; }
    enum fs_result r = persist_data_partition(mbr, device->sectors, &v.start, &v.sectors);
    if (r != FS_OK) { return FS_UNSUPPORTED; }
    if (v.sectors < 2u * SECTORS_PER_GIB || v.sectors > 64u * SECTORS_PER_GIB || v.sectors % SECTORS_PER_GIB) {
        return FS_UNSUPPORTED;
    }
    v.bitmap_bytes = v.sectors / SECTORS_PER_BLOCK / 8;
    v.slot_blocks = 1 + (v.bitmap_bytes + INDEX_LIMIT) / EXTENT_BLOCK;
    v.first_block = 2 + DATA_EXTENT_SLOTS * v.slot_blocks;
    r = superblocks(&v, &v.superblocks);
    if (r != FS_OK) { return r; }
    struct checkpoint checkpoints[DATA_EXTENT_SLOTS] = {0};
    for (unsigned i = 0; i < DATA_EXTENT_SLOTS; ++i) {
        r = read_checkpoint(&v, i, &checkpoints[i]);
        if (r != FS_OK) { return r; }
    }
    for (unsigned attempt = 0; attempt < DATA_EXTENT_SLOTS; ++attempt) {
        unsigned best = 0;
        for (unsigned i = 1; i < DATA_EXTENT_SLOTS; ++i) {
            if (checkpoints[i].status.generation > checkpoints[best].status.generation) { best = i; }
        }
        if (!checkpoints[best].status.generation) { break; }
        r = verify(&v, best, &checkpoints[best], &v);
        if (r == FS_OK) {
            *out = v;
            return FS_OK;
        }
        if (r != FS_CORRUPT) { return r; }
        checkpoints[best].status.generation = 0;
    }
    return FS_CORRUPT;
}
enum fs_result data_extents_check(const struct data_extents *v, struct data_extent_report *out)
{
    if (!v || !out) { return FS_BAD_ARGUMENT; }
    if (!v->generation) { return FS_NOT_READY; }
    struct data_extent_report report = {.mounted_slot = v->slot, .mounted_generation = v->generation};
    enum fs_result r = superblocks(v, &report.superblocks);
    if (r != FS_OK) { return r == FS_UNSUPPORTED ? FS_CORRUPT : r; }
    for (unsigned i = 0; i < DATA_EXTENT_SLOTS; ++i) {
        struct checkpoint c = {0};
        r = read_checkpoint(v, i, &c);
        if (r != FS_OK) { return r; }
        if (c.status.generation) {
            r = verify(v, i, &c, NULL);
            if (r != FS_OK && r != FS_CORRUPT) { return r; }
            if (r == FS_OK) {
                c.status.state = DATA_EXTENT_VALID;
                c.status.matches_mounted = i == v->slot && c.status.generation == v->generation &&
                    equal(v->digest, c.digest, sizeof(v->digest));
            }
        }
        report.slots[i] = c.status;
    }
    *out = report;
    return FS_OK;
}

static enum fs_result lookup(const struct data_extents *v, const char *path, const unsigned char **entry)
{
    if (!v || !path || path[0] != '/') { return FS_BAD_ARGUMENT; }
    if (!v->generation) { return FS_NOT_READY; }
    unsigned length = 0;
    while (length <= PATH_LIMIT && path[1 + length]) { ++length; }
    if (length > PATH_LIMIT) { return FS_PATH_TOO_LONG; }
    *entry = NULL;
    if (!length) { return FS_OK; }
    bool found;
    unsigned pos = search(v->index, v->entries, v->nodes, (const unsigned char *)path + 1, length, &found);
    if (!found) { return FS_NOT_FOUND; }
    *entry = v->index + v->entries[pos];
    return FS_OK;
}
enum fs_result data_extents_stat(const struct data_extents *v, const char *path, bool *is_dir, uint64_t *size)
{
    if (!is_dir || !size) { return FS_BAD_ARGUMENT; }
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r == FS_OK) {
        *is_dir = !entry || directory(entry);
        *size = entry ? u64(entry + 8) : 0;
    }
    return r;
}
enum fs_result data_extents_metadata(const struct data_extents *v, const char *path, struct fs_metadata *out)
{
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry) {
        *out = (struct fs_metadata){.mode = FS_MODE_DIR | 0777, .links = 1};
        return FS_OK;
    }
    uint64_t inode = inode_number(entry);
    unsigned kind = entry_kind(entry), links = 1;
    if (inode) {
        links = 0;
        for (unsigned i = 0; i < v->nodes; ++i) { links += inode_number(v->index + v->entries[i]) == inode; }
    }
    unsigned type = kind == KIND_DIR ? FS_MODE_DIR : kind == KIND_LINK ? FS_MODE_LINK : FS_MODE_FILE;
    *out = (struct fs_metadata){
        inode,
        u64(entry + 8),
        inode ? u64(entry + 56) : 0,
        inode ? u64(entry + 64) : 0,
        type | entry_mode(entry),
        links,
        entry_uid(entry),
        entry_gid(entry)};
    return FS_OK;
}
enum fs_result
data_extents_readlink(const struct data_extents *v, const char *path, char *buffer, size_t limit, size_t *count)
{
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry || entry_kind(entry) != KIND_LINK) { return FS_BAD_ARGUMENT; }
    return data_extents_read(v, path, 0, buffer, limit, count);
}
static void emit_entry(const unsigned char *entry, unsigned parent, ramfs_emit emit, void *context)
{
    char name[RAMFS_NAME_MAX + 1];
    const unsigned char *path = entry_path(entry);
    unsigned start = parent ? parent + 1 : 0, length = u16(entry) - start;
    memcpy(name, path + start, length);
    name[length] = 0;
    emit(name, directory(entry), (size_t)u64(entry + 8), context);
}
enum fs_result data_extents_list(const struct data_extents *v, const char *path, ramfs_emit emit, void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (entry && !directory(entry)) {
        emit_entry(entry, parent_length(entry_path(entry), u16(entry)), emit, context);
        return FS_OK;
    }
    unsigned length = entry ? u16(entry) : 0;
    for (unsigned i = 0; i < v->nodes; ++i) {
        const unsigned char *child = v->index + v->entries[i];
        const unsigned char *name = entry_path(child);
        if (parent_length(name, u16(child)) == length && equal(name, path + 1, length)) {
            emit_entry(child, length, emit, context);
        }
    }
    return FS_OK;
}
static enum fs_result read_bytes(const struct data_extents *v, uint64_t offset, unsigned char *out, size_t bytes)
{
    unsigned char sector[SECTOR_BYTES];
    while (bytes) {
        unsigned skip = (unsigned)(offset % SECTOR_BYTES);
        size_t take;
        enum fs_result r;
        if (!skip && bytes >= SECTOR_BYTES) {
            unsigned count =
                (unsigned)(bytes / SECTOR_BYTES > BLOCK_BATCH_SECTORS ? BLOCK_BATCH_SECTORS : bytes / SECTOR_BYTES);
            r = sectors(v, offset / SECTOR_BYTES, count, out);
            take = count * SECTOR_BYTES;
        } else {
            take = SECTOR_BYTES - skip;
            if (take > bytes) { take = bytes; }
            r = sectors(v, offset / SECTOR_BYTES, 1, sector);
            if (r == FS_OK) { memcpy(out, sector + skip, take); }
        }
        if (r != FS_OK) { return r; }
        offset += take;
        out += take;
        bytes -= take;
    }
    return FS_OK;
}
enum fs_result data_extents_read(
    const struct data_extents *v, const char *path, uint64_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (!buffer || !count) { return FS_BAD_ARGUMENT; }
    *count = 0;
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry || directory(entry)) { return FS_IS_DIR; }
    uint64_t size = u64(entry + 8);
    if (offset >= size || !capacity) { return FS_OK; }
    size_t bytes = capacity;
    if (size - offset < bytes) { bytes = (size_t)(size - offset); }
    const unsigned char *run = entry_runs(entry);
    size_t done = 0;
    for (uint32_t i = 0; i < u32(entry + 4) && done < bytes; ++i, run += RUN_BYTES) {
        uint64_t length = (uint64_t)u32(run + 8) * EXTENT_BLOCK;
        if (offset >= length) {
            offset -= length;
            continue;
        }
        size_t take = bytes - done;
        if (length - offset < take) { take = (size_t)(length - offset); }
        r = read_bytes(v, u64(run) * EXTENT_BLOCK + offset, (unsigned char *)buffer + done, take);
        if (r != FS_OK) { return r; }
        done += take;
        offset = 0;
    }
    if (done != bytes) { return FS_CORRUPT; }
    *count = done;
    return FS_OK;
}

struct extent_edit {
    const unsigned char *old, *replaced, *reuse;
    const char *path;
    const void *bytes;
    uint32_t size, offset;
    size_t count;
    unsigned mode, uid, gid;
    bool preserve, directory, interrupt, symlink, hardlink, change_mode, change_owner, touch, clone;
};

/* Load a whole file before allowing an in-memory edit to preserve its bytes. */
enum fs_result data_extents_load_verified(const struct data_extents *v, const char *path, void *bytes, size_t length)
{
    const unsigned char *entry;
    enum fs_result r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry || directory(entry)) { return FS_IS_DIR; }
    if (u64(entry + 8) != length) { return FS_CORRUPT; }
    size_t read;
    r = data_extents_read(v, path, 0, bytes, length, &read);
    if (r != FS_OK) { return r; }
    return read == length && digest_ok(bytes, read, entry + 16) ? FS_OK : FS_CORRUPT;
}

static enum fs_result can_mutate(const struct data_extents *v)
{
    if (!v || !v->generation) { return FS_NOT_READY; }
    if (v->failed) { return FS_IO; }
    if (!v->writable) { return FS_READ_ONLY; }
    return v->generation < INT64_MAX ? FS_OK : FS_NO_SPACE;
}
enum fs_result data_extents_sync(struct data_extents *v)
{
    if (!v || !v->generation) { return FS_NOT_READY; }
    if (v->failed) { return FS_IO; }
    if (!v->writable) { return FS_OK; }
    if (block_flush(&v->disk) == BLOCK_OK) { return FS_OK; }
    v->failed = true;
    v->write_phase = "sync";
    return FS_IO;
}
enum fs_result data_extents_enable_writes(struct data_extents *v)
{
    if (!v || !v->generation) { return FS_NOT_READY; }
    if (v->failed) { return FS_IO; }
    if (v->writable) { return FS_OK; }
    if (!v->disk.write || !v->disk.flush) { return FS_READ_ONLY; }
    if (block_flush(&v->disk) != BLOCK_OK) { return FS_IO; }
    v->writable = true;
    return FS_OK;
}

/* A digest-consistent but damaged older payload still occupies its extents.
 * Conservatively reserve its bitmap as well as every complete generation. */
static enum fs_result
retained_blocks(const struct data_extents *v, unsigned target, unsigned char *occupied, unsigned char *scratch)
{
    bool mounted = false;
    for (unsigned i = 0; i < DATA_EXTENT_SLOTS; ++i) {
        if (i == target) { continue; }
        struct checkpoint c = {0};
        enum fs_result r = read_checkpoint(v, i, &c);
        if (r != FS_OK) { return r; }
        if (!c.status.generation) { continue; }
        r = sectors(
            v, (slot_block(v, i) + 1) * SECTORS_PER_BLOCK, (c.bytes + SECTOR_BYTES - 1) / SECTOR_BYTES, scratch);
        if (r != FS_OK) { return r; }
        if (!digest_ok(scratch, c.bytes, c.digest)) { continue; }
        if (i == v->slot) { mounted = c.status.generation == v->generation && equal(v->digest, c.digest, 32); }
        for (unsigned at = 0; at < v->bitmap_bytes; ++at) { occupied[at] |= scratch[at]; }
    }
    return mounted ? FS_OK : FS_CORRUPT;
}
static void mark_blocks(unsigned char *map, uint32_t first, uint32_t count)
{
    while (count) {
        unsigned bit = first % 8, take = 8 - bit;
        if (take > count) { take = count; }
        map[first / 8] |= (unsigned char)(((1u << take) - 1) << bit);
        first += take;
        count -= take;
    }
}
static void record_allocation(unsigned char *map, const unsigned char *entry, uint64_t *used)
{
    const unsigned char *run = entry_runs(entry);
    for (unsigned i = 0; i < u32(entry + 4); ++i, run += RUN_BYTES) {
        unsigned count = u32(run + 8);
        mark_blocks(map, (uint32_t)u64(run), count);
        *used += count;
    }
}
static bool block_taken(const unsigned char *map, uint32_t block)
{ return (map[block / 8] & (1u << (block % 8))) != 0; }
static enum fs_result
allocate_runs(const struct data_extents *v, const unsigned char *occupied, unsigned char *entry, unsigned char *end)
{
    uint32_t need = ((uint32_t)u64(entry + 8) + EXTENT_BLOCK - 1) / EXTENT_BLOCK;
    uint32_t at = v->first_block, limit = v->sectors / SECTORS_PER_BLOCK, runs = 0;
    unsigned char *run = (unsigned char *)entry_runs(entry);
    while (need) {
        while (at < limit && block_taken(occupied, at)) { at += at % 8 == 0 && occupied[at / 8] == 0xff ? 8 : 1; }
        if (at == limit || (size_t)(end - run) < RUN_BYTES) { return FS_NO_SPACE; }
        uint32_t first = at;
        while (at < limit && at - first < need && !block_taken(occupied, at)) { ++at; }
        put64(run, first);
        put32(run + 8, at - first);
        run += RUN_BYTES;
        need -= at - first;
        ++runs;
    }
    put32(entry + 4, runs);
    return FS_OK;
}
static enum fs_result plan_edit(
    const struct data_extents *v, const struct extent_edit *edit, unsigned char *body, const unsigned char *occupied,
    struct checkpoint *c, unsigned char **created)
{
    memset(body, 0, v->bitmap_bytes);
    unsigned char *index = body + v->bitmap_bytes, *at = index, *end = index + INDEX_LIMIT;
    const unsigned char *primary = NULL;
    bool replace_inode =
        edit->path && (!edit->reuse || edit->change_mode || edit->change_owner || edit->hardlink || edit->touch);
    uint64_t old_inode = inode_number(edit->old);
    if (edit->path) {
        const unsigned char *source = edit->reuse;
        unsigned length = 0;
        while (edit->path[1 + length]) { ++length; }
        unsigned runs = source ? u32(source + 4) : 0;
        const unsigned char *metadata = source ? source : edit->old;
        unsigned uid = edit->change_owner ? edit->uid : (metadata && !edit->clone ? entry_uid(metadata) : current_uid);
        unsigned gid = edit->change_owner ? edit->gid : (metadata && !edit->clone ? entry_gid(metadata) : current_gid);
        unsigned header = RECORD_BYTES + META_BYTES + ((uid || gid) ? OWNER_BYTES : 0);
        if ((size_t)(end - at) < header + length + RUN_BYTES * runs) { return FS_NO_SPACE; }
        if (source) {
            memcpy(at, source, RECORD_BYTES);
        } else {
            memset(at, 0, RECORD_BYTES);
            put16(at + 2, edit->directory ? KIND_DIR : edit->symlink ? KIND_LINK : KIND_FILE);
            put64(at + 8, edit->size);
        }
        uint64_t inode = edit->clone ? 0 : inode_number(metadata);
        uint64_t created_at = inode ? u64(metadata + 56) : edit_time;
        uint64_t modified = source && !edit->touch ? (inode ? u64(metadata + 64) : 0) : edit_time;
        unsigned mode = edit->change_mode ? edit->mode
            : metadata                    ? entry_mode(metadata)
            : edit->symlink               ? 0777
                                          : (edit->directory ? 0777 : 0666) & ~create_mask;
        put_metadata(at, inode ? inode : v->generation + 1, created_at, modified, mode, uid, gid);
        put16(at, length);
        memcpy((void *)entry_path(at), edit->path + 1, length);
        if (source) {
            memcpy((void *)entry_runs(at), entry_runs(source), RUN_BYTES * runs);
        } else if (!edit->directory) {
            enum fs_result r = allocate_runs(v, occupied, at, end);
            if (r != FS_OK) { return r; }
            *created = at;
        }
        primary = at;
        record_allocation(body, at, &c->used);
        at += record_bytes(at);
        ++c->nodes;
    }
    for (unsigned i = 0; i < v->nodes; ++i) {
        const unsigned char *entry = v->index + v->entries[i];
        if ((entry == edit->old && !edit->hardlink) || entry == edit->replaced) { continue; }
        if (c->nodes == DATA_EXTENT_NODES) { return FS_NO_NODES; }
        if (replace_inode && (entry == edit->old || (old_inode && inode_number(entry) == old_inode))) {
            unsigned length = u16(entry), head = header_bytes(primary), runs = u32(primary + 4) * RUN_BYTES;
            if ((size_t)(end - at) < head + length + runs) { return FS_NO_SPACE; }
            memcpy(at, primary, head);
            put16(at, length);
            memcpy(at + head, entry_path(entry), length);
            memcpy(at + head + length, entry_runs(primary), runs);
        } else {
            unsigned bytes = record_bytes(entry);
            if ((size_t)(end - at) < bytes) { return FS_NO_SPACE; }
            memcpy(at, entry, bytes);
            if (!find_inode(index, at, inode_number(entry)) && !shared_payload(index, at)) {
                record_allocation(body, at, &c->used);
            }
        }
        at += record_bytes(at);
        ++c->nodes;
    }
    c->bytes = (uint32_t)(at - body);
    return FS_OK;
}

static enum fs_result write_sectors(struct data_extents *v, uint64_t first, const unsigned char *bytes, unsigned count)
{
    if (first >= v->sectors || count > v->sectors - first) { return FS_CORRUPT; }
    for (unsigned i = 0; i < count; ++i) {
        if (block_stage_write(&v->disk, v->start + first + i, bytes + i * SECTOR_BYTES) != BLOCK_OK) { return FS_IO; }
    }
    return FS_OK;
}
static enum fs_result readback(const struct data_extents *v, uint64_t first, const unsigned char *bytes, unsigned count)
{
    unsigned char buffer[EXTENT_BLOCK];
    while (count) {
        unsigned n = count < SECTORS_PER_BLOCK ? count : SECTORS_PER_BLOCK;
        enum fs_result r = sectors(v, first, n, buffer);
        if (r != FS_OK) { return r; }
        if (!equal(buffer, bytes, n * SECTOR_BYTES)) { return FS_CORRUPT; }
        first += n;
        count -= n;
        bytes += n * SECTOR_BYTES;
    }
    return FS_OK;
}
static enum fs_result write_barrier(struct data_extents *v, uint64_t first, const unsigned char *bytes, unsigned count)
{
    enum fs_result r = write_sectors(v, first, bytes, count);
    if (r != FS_OK) { return r; }
    if (block_flush(&v->disk) != BLOCK_OK) { return FS_IO; }
    return readback(v, first, bytes, count);
}
static enum fs_result write_contents(struct data_extents *v, const struct extent_edit *edit, unsigned char *entry)
{
    unsigned char block[EXTENT_BLOCK];
    uint32_t at = 0;
    struct sha256 hash;
    sha256_init(&hash);
    const unsigned char *run = entry_runs(entry);
    for (unsigned i = 0; i < u32(entry + 4); ++i, run += RUN_BYTES) {
        for (unsigned b = 0; b < u32(run + 8); ++b) {
            memset(block, 0, sizeof(block));
            unsigned n = edit->size - at;
            if (n > EXTENT_BLOCK) { n = EXTENT_BLOCK; }
            if (edit->preserve) {
                size_t read;
                enum fs_result r = data_extents_read(v, edit->path, at, block, n, &read);
                if (r != FS_OK) { return r; }
            }
            uint32_t first = at > edit->offset ? at : edit->offset;
            uint32_t last = at + n, patch_end = edit->offset + (uint32_t)edit->count;
            if (last > patch_end) { last = patch_end; }
            if (last > first) {
                memcpy(block + (first - at), (const unsigned char *)edit->bytes + (first - edit->offset), last - first);
            }
            sha256_update(&hash, block, n);
            enum fs_result r = write_sectors(v, (u64(run) + b) * SECTORS_PER_BLOCK, block, SECTORS_PER_BLOCK);
            if (r != FS_OK) { return r; }
            at += n;
        }
    }
    sha256_final(&hash, entry + 16);
    if (block_flush(&v->disk) != BLOCK_OK) { return FS_IO; }
    return validate_file(v, entry);
}
static void make_header(unsigned char header[EXTENT_BLOCK], const struct checkpoint *c, uint64_t generation)
{
    memset(header, 0, EXTENT_BLOCK);
    memcpy(header, "OUROSX06", 8);
    put64(header + 8, generation);
    put32(header + 16, c->bytes);
    put32(header + 20, c->nodes);
    put64(header + 24, c->used);
    memcpy(header + 32, c->digest, 32);
    hash_bytes(header, 64, header + 64);
}
static void adopt_edit(
    struct data_extents *v, uint64_t work, unsigned work_pages, uint32_t *entries, const struct checkpoint *c,
    unsigned target)
{
    if (v->index_pages) { (void)page_free_run((uintptr_t)v->index, v->index_pages); }
    (void)kfree(v->entries);
    unsigned map_pages = v->bitmap_bytes / EXTENT_BLOCK, used_pages = (c->bytes + EXTENT_BLOCK - 1) / EXTENT_BLOCK;
    (void)page_free_run(work, map_pages);
    if (work_pages > used_pages) {
        (void)page_free_run(work + (uint64_t)used_pages * EXTENT_BLOCK, work_pages - used_pages);
    }
    v->index_pages = used_pages - map_pages;
    v->index = v->index_pages ? (const void *)(uintptr_t)(work + v->bitmap_bytes) : NULL;
    v->entries = entries;
    v->nodes = c->nodes;
    v->slot = target;
    ++v->generation;
    memcpy(v->digest, c->digest, 32);
}
static enum fs_result commit_edit(struct data_extents *v, const struct extent_edit *edit)
{
    unsigned map_pages = v->bitmap_bytes / EXTENT_BLOCK, work_pages = map_pages + INDEX_LIMIT / EXTENT_BLOCK;
    unsigned target = (unsigned)(v->generation % DATA_EXTENT_SLOTS);
    uint64_t work, map;
    if (!page_alloc_run(work_pages, &work)) { return FS_NO_MEMORY; }
    if (!page_alloc_run(map_pages, &map)) {
        (void)page_free_run(work, work_pages);
        return FS_NO_MEMORY;
    }
    unsigned char *body = (void *)(uintptr_t)work, *occupied = (void *)(uintptr_t)map;
    memset(occupied, 0, v->bitmap_bytes);
    uint32_t *entries = NULL;
    unsigned char *created = NULL;
    struct checkpoint c = {.status.generation = v->generation + 1};
    v->write_phase = "retained checkpoints";
    enum fs_result r = retained_blocks(v, target, occupied, body);
    if (r != FS_OK) {
        v->failed = true;
        goto out;
    }
    r = plan_edit(v, edit, body, occupied, &c, &created);
    if (r != FS_OK) { goto out; }
    if (c.nodes) {
        entries = kcalloc(c.nodes, sizeof(*entries));
        if (!entries) {
            r = FS_NO_MEMORY;
            goto out;
        }
    }
    memcpy(occupied, body, v->bitmap_bytes);
    if (!valid_index(v, &c, occupied, body + v->bitmap_bytes, entries)) {
        r = FS_CORRUPT;
        goto out;
    }
    (void)page_free_run(map, map_pages);
    map_pages = 0;

    unsigned char header[EXTENT_BLOCK] = {0};
    uint64_t first = slot_block(v, target) * SECTORS_PER_BLOCK;
    v->write_phase = "retire checkpoint";
    r = write_barrier(v, first, header, SECTORS_PER_BLOCK);
    if (r != FS_OK) { goto failed; }
    v->write_phase = "payload";
    if (created) {
        r = write_contents(v, edit, created);
        if (r != FS_OK) { goto failed; }
        uint64_t inode = inode_number(created);
        for (unsigned char *p = created + record_bytes(created); p < body + c.bytes; p += record_bytes(p)) {
            if (inode_number(p) == inode) { memcpy(p + 16, created + 16, 32); }
        }
    }
    v->write_phase = "index";
    unsigned count = (c.bytes + SECTOR_BYTES - 1) / SECTOR_BYTES;
    memset(body + c.bytes, 0, count * SECTOR_BYTES - c.bytes);
    hash_bytes(body, c.bytes, c.digest);
    r = write_barrier(v, first + SECTORS_PER_BLOCK, body, count);
    if (r != FS_OK) { goto failed; }
    if (edit->interrupt) {
        v->write_phase = "test interruption";
        v->failed = true;
        goto out;
    }
    v->write_phase = "publish checkpoint";
    make_header(header, &c, v->generation + 1);
    r = write_barrier(v, first, header, SECTORS_PER_BLOCK);
    if (r != FS_OK) { goto failed; }
    adopt_edit(v, work, work_pages, entries, &c, target);
    v->write_phase = NULL;
    return FS_OK;
failed:
    block_discard_staged(&v->disk);
    v->failed = true;
out:
    if (map_pages) { (void)page_free_run(map, map_pages); }
    (void)page_free_run(work, work_pages);
    (void)kfree(entries);
    return r;
}

static enum fs_result mutation_parent(const struct data_extents *v, const unsigned char *path, unsigned length)
{
    unsigned parent = parent_length(path, length);
    if (!parent) { return FS_OK; }
    bool found;
    unsigned i = search(v->index, v->entries, v->nodes, path, parent, &found);
    if (!found) { return FS_NOT_FOUND; }
    const unsigned char *entry = v->index + v->entries[i];
    if (!directory(entry)) { return FS_NOT_DIR; }
    return entry_allows(entry, 0300) ? FS_OK : FS_ACCESS;
}
static enum fs_result target_entry(const struct data_extents *v, const char *path, const unsigned char **entry)
{
    if (!path || path[0] != '/') { return FS_BAD_ARGUMENT; }
    unsigned length = 0;
    while (length <= PATH_LIMIT && path[1 + length]) { ++length; }
    if (length > PATH_LIMIT) { return FS_PATH_TOO_LONG; }
    if (!length || !valid_path((const unsigned char *)path + 1, length)) { return FS_INVALID_PATH; }
    enum fs_result r = mutation_parent(v, (const unsigned char *)path + 1, length);
    if (r != FS_OK) { return r; }
    r = lookup(v, path, entry);
    if (r == FS_NOT_FOUND) {
        *entry = NULL;
        return FS_OK;
    }
    return r;
}
static enum fs_result change_file(struct data_extents *v, struct extent_edit *edit, bool touch)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    r = target_entry(v, edit->path, &edit->old);
    if (r != FS_OK) { return r; }
    if (edit->old && directory(edit->old)) { return FS_IS_DIR; }
    if (edit->old && (entry_kind(edit->old) != KIND_FILE || !entry_allows(edit->old, 0200))) { return FS_ACCESS; }
    if (edit->preserve && !edit->old) { return FS_NOT_FOUND; }
    if (edit->preserve && edit->size) {
        if (u64(edit->old + 8) > DATA_EXTENT_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
        r = validate_file(v, edit->old);
        if (r != FS_OK) {
            v->failed = true;
            v->write_phase = "existing payload";
            return r;
        }
    }
    if (touch && edit->old) {
        uint64_t previous = inode_number(edit->old) ? u64(edit->old + 64) : 0;
        if (previous == edit_time) { return FS_OK; }
        edit->reuse = edit->old;
        edit->touch = true;
    }
    return commit_edit(v, edit);
}
enum fs_result data_extents_write(struct data_extents *v, const char *path, const void *bytes, size_t count, bool touch)
{
    if ((!bytes && count) || (touch && count)) { return FS_BAD_ARGUMENT; }
    if (count > DATA_EXTENT_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
    struct extent_edit edit = {.path = path, .bytes = bytes, .size = (uint32_t)count, .count = count};
    return change_file(v, &edit, touch);
}
enum fs_result data_extents_patch(
    struct data_extents *v, const char *path, uint32_t size, uint32_t offset, const void *bytes, size_t count)
{
    if (size > DATA_EXTENT_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
    if ((!bytes && count) || offset > size || count > size - offset) { return FS_BAD_ARGUMENT; }
    struct extent_edit edit = {
        .path = path, .bytes = bytes, .size = size, .offset = offset, .count = count, .preserve = true};
    return change_file(v, &edit, false);
}
enum fs_result data_extents_mkdir(struct data_extents *v, const char *path)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    const unsigned char *entry;
    r = target_entry(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (entry) { return FS_EXISTS; }
    const struct extent_edit edit = {.path = path, .directory = true};
    return commit_edit(v, &edit);
}
enum fs_result data_extents_remove(struct data_extents *v, const char *path, bool is_dir)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    const unsigned char *entry;
    r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry) { return FS_BUSY; }
    if (is_dir != directory(entry)) { return is_dir ? FS_NOT_DIR : FS_IS_DIR; }
    r = mutation_parent(v, entry_path(entry), u16(entry));
    if (r != FS_OK) { return r; }
    if (is_dir) {
        unsigned length = u16(entry);
        for (unsigned i = 0; i < v->nodes; ++i) {
            const unsigned char *p = v->index + v->entries[i], *name = entry_path(p);
            if (u16(p) > length && name[length] == '/' && equal(name, entry_path(entry), length)) {
                return FS_NOT_EMPTY;
            }
        }
    }
    const struct extent_edit edit = {.old = entry};
    return commit_edit(v, &edit);
}
enum fs_result data_extents_move(struct data_extents *v, const char *from, const char *to, bool replace)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    const unsigned char *old, *entry;
    r = lookup(v, from, &old);
    if (r != FS_OK) { return r; }
    if (!old || directory(old)) { return FS_IS_DIR; }
    r = mutation_parent(v, entry_path(old), u16(old));
    if (r != FS_OK) { return r; }
    r = target_entry(v, to, &entry);
    if (r != FS_OK) { return r; }
    if (entry == old) { return FS_OK; }
    if (entry && !replace) { return FS_EXISTS; }
    if (entry && directory(entry)) { return FS_IS_DIR; }
    if (entry && inode_number(old) && inode_number(entry) == inode_number(old)) { return FS_OK; }
    const struct extent_edit edit = {.path = to, .old = old, .replaced = entry, .reuse = old};
    return commit_edit(v, &edit);
}
enum fs_result data_extents_chmod(struct data_extents *v, const char *path, unsigned mode)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    if (mode & ~0777u) { return FS_BAD_ARGUMENT; }
    const unsigned char *entry;
    r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry || entry_kind(entry) == KIND_LINK) { return FS_UNSUPPORTED; }
    if (current_uid && current_uid != entry_uid(entry)) { return FS_ACCESS; }
    return commit_edit(
        v, &(struct extent_edit){.path = path, .old = entry, .reuse = entry, .mode = mode, .change_mode = true});
}
enum fs_result data_extents_chown(struct data_extents *v, const char *path, unsigned uid, unsigned gid)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    if (current_uid) { return FS_ACCESS; }
    const unsigned char *entry;
    r = lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (!entry || entry_kind(entry) == KIND_LINK) { return FS_UNSUPPORTED; }
    return commit_edit(
        v,
        &(struct extent_edit){
            .path = path, .old = entry, .reuse = entry, .uid = uid, .gid = gid, .change_owner = true});
}
enum fs_result data_extents_link(struct data_extents *v, const char *from, const char *to)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    const unsigned char *old, *entry;
    r = lookup(v, from, &old);
    if (r != FS_OK) { return r; }
    if (!old || directory(old)) { return FS_IS_DIR; }
    if (entry_kind(old) == KIND_LINK) { return FS_UNSUPPORTED; }
    r = target_entry(v, to, &entry);
    if (r != FS_OK) { return r; }
    if (entry) { return FS_EXISTS; }
    return commit_edit(v, &(struct extent_edit){.path = to, .old = old, .reuse = old, .hardlink = true});
}
enum fs_result data_extents_clone(struct data_extents *v, const char *from, const char *to)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    const unsigned char *source, *target;
    r = lookup(v, from, &source);
    if (r != FS_OK) { return r; }
    if (!source || entry_kind(source) != KIND_FILE) { return FS_UNSUPPORTED; }
    r = target_entry(v, to, &target);
    if (r != FS_OK) { return r; }
    if (target) { return FS_EXISTS; }
    return commit_edit(v, &(struct extent_edit){.path = to, .reuse = source, .clone = true});
}
enum fs_result data_extents_symlink(struct data_extents *v, const char *target, const char *path)
{
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    size_t bytes = 0;
    while (bytes < RAMFS_PATH_MAX && target[bytes]) { ++bytes; }
    if (!bytes || bytes == RAMFS_PATH_MAX) { return FS_INVALID_PATH; }
    const unsigned char *old;
    r = target_entry(v, path, &old);
    if (r != FS_OK) { return r; }
    if (old) { return FS_EXISTS; }
    return commit_edit(
        v,
        &(struct extent_edit){.path = path, .bytes = target, .count = bytes, .size = (uint32_t)bytes, .symlink = true});
}
enum fs_result data_extents_interruption_test(struct data_extents *v)
{
    static const char path[] = "/cut32.txt", before[] = "before-cut", after[] = "staged-new";
    enum fs_result r = can_mutate(v);
    if (r != FS_OK) { return r; }
    char bytes[sizeof(before)];
    size_t count;
    r = data_extents_read(v, path, 0, bytes, sizeof(bytes), &count);
    if (r != FS_OK) { return r; }
    if (count != sizeof(before) - 1 || !equal((const unsigned char *)bytes, before, count)) { return FS_INVALID_PATH; }
    struct extent_edit edit = {
        .path = path, .bytes = after, .size = sizeof(after) - 1, .count = sizeof(after) - 1, .interrupt = true};
    return change_file(v, &edit, false);
}
