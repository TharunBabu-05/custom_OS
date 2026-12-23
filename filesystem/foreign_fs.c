#include "foreign_fs.h"
#include <string.h>

static unsigned u16(const unsigned char *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t u32(const unsigned char *p) { return u16(p) | (uint32_t)u16(p + 2) << 16; }
static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static enum fs_result fetch(const struct foreign_fs *f, uint64_t at, void *out, size_t bytes)
{ return at <= f->bytes && bytes <= f->bytes - at ? f->read(f->context, at, out, bytes) : FS_CORRUPT; }

static enum fs_result ext_inode(const struct foreign_fs *f, uint32_t index, struct foreign_node *node)
{
    if (!index || index > f->inodes) { return FS_CORRUPT; }
    unsigned char desc[32], inode[128];
    uint64_t group = (index - 1) / f->inodes_per_group;
    if (group >= f->groups) { return FS_CORRUPT; }
    enum fs_result r = fetch(f, f->table + group * 32, desc, sizeof(desc));
    if (r != FS_OK) { return r; }
    uint64_t start = u32(desc + 8), offset = (uint64_t)((index - 1) % f->inodes_per_group) * f->inode_bytes;
    if (!start || start >= f->units || offset >= f->bytes - start * f->unit) { return FS_CORRUPT; }
    r = fetch(f, start * f->unit + offset, inode, sizeof(inode));
    if (r != FS_OK) { return r; }
    unsigned type = u16(inode) & 0xf000;
    if (type != 0x4000 && type != 0x8000) { return FS_UNSUPPORTED; }
    uint32_t flags = u32(inode + 32);
    if (!(flags & 0x80000) || (flags & ~(0x80000u | 0x10000u | 0x10u | 0x20u))) { return FS_UNSUPPORTED; }
    uint64_t bytes = u32(inode + 4) | (uint64_t)u32(inode + 108) << 32;
    if (!u16(inode + 26) || bytes > f->bytes) { return FS_CORRUPT; }
    *node = (struct foreign_node){.bytes = bytes, .initialized = bytes, .directory = type == 0x4000};
    memcpy(node->extents, inode + 40, sizeof(node->extents));
    return FS_OK;
}

static enum fs_result exfat_mount(struct foreign_fs *f, const unsigned char *b)
{
    unsigned sector_shift = b[108], cluster_shift = b[109];
    if (sector_shift != 9 || cluster_shift > 7 || b[110] != 1 || u16(b + 104) != 0x100 || (u16(b + 106) & 6) ||
        u16(b + 510) != 0xaa55) {
        return FS_UNSUPPORTED;
    }
    uint64_t volume = u64(b + 72), fat = u32(b + 80), fat_sectors = u32(b + 84), heap = u32(b + 88);
    uint32_t clusters = u32(b + 92), root = u32(b + 96);
    uint64_t sectors_per_cluster = 1u << cluster_shift;
    if (!clusters || clusters > 0xfffffff5 || volume > f->bytes / 512 || fat < 24 || fat > heap ||
        fat_sectors > heap - fat || fat_sectors * 128 < (uint64_t)clusters + 2 || heap > volume ||
        clusters > (volume - heap) / sectors_per_cluster || root < 2 || root - 2 >= clusters) {
        return FS_CORRUPT;
    }
    unsigned char sector[512];
    uint32_t checksum = 0;
    for (unsigned i = 0; i < 12; ++i) {
        enum fs_result r = fetch(f, i * 512, sector, sizeof(sector));
        if (r != FS_OK) { return r; }
        if (i == 11) {
            for (unsigned at = 0; at < 512; at += 4) {
                if (u32(sector + at) != checksum) { return FS_CORRUPT; }
            }
        } else {
            for (unsigned at = 0; at < 512; ++at) {
                if (!i && (at == 106 || at == 107 || at == 112)) { continue; }
                checksum = (checksum >> 1 | checksum << 31) + sector[at];
            }
        }
    }
    f->kind = FOREIGN_EXFAT;
    f->bytes = volume * 512;
    f->unit = (uint32_t)(sectors_per_cluster * 512);
    f->table = fat * 512;
    f->heap = heap * 512;
    f->units = clusters;
    f->root = root;
    return FS_OK;
}

enum fs_result foreign_mount(struct foreign_fs *out, foreign_read read, void *context, uint64_t bytes)
{
    if (!out || !read || bytes < 2048) { return FS_BAD_ARGUMENT; }
    unsigned char b[1024];
    struct foreign_fs f = {.read = read, .context = context, .bytes = bytes};
    enum fs_result r = fetch(&f, 0, b, 512);
    if (r != FS_OK) { return r; }
    static const unsigned char exfat[] = "EXFAT   ";
    unsigned name = 0;
    while (name < 8 && exfat[name] == b[3 + name]) { ++name; }
    if (name == 8) {
        r = exfat_mount(&f, b);
    } else {
        r = fetch(&f, 1024, b, sizeof(b));
        if (r != FS_OK) { return r; }
        if (u16(b + 56) != 0xef53) { return FS_UNSUPPORTED; }
        unsigned shift = u32(b + 24), incompat = u32(b + 96), ro = u32(b + 100);
        /* Clean, non-indexed extents, 32-bit group descriptors, no feature
         * requiring journal replay or checksum/metadata transformations. */
        if (shift > 2 || u32(b + 28) != shift || u16(b + 58) != 1 || (incompat & ~0x42u) || !(incompat & 0x40) ||
            (ro & ~0x0bu) || (u32(b + 92) & ~0x3cu)) {
            return FS_UNSUPPORTED;
        }
        f.unit = 1024u << shift;
        f.units = u32(b + 4);
        f.inodes = u32(b);
        f.inodes_per_group = u32(b + 40);
        f.inode_bytes = u16(b + 88);
        uint32_t first = u32(b + 20), per_group = u32(b + 32);
        if (first != (shift == 0 ? 1u : 0u) || f.units <= first || f.units > bytes / f.unit || !per_group ||
            !f.inodes || !f.inodes_per_group || f.inode_bytes < 128 || f.inode_bytes > f.unit ||
            (f.inode_bytes & (f.inode_bytes - 1))) {
            return FS_CORRUPT;
        }
        f.groups = (f.units - first + per_group - 1) / per_group;
        f.table = (uint64_t)(first + 1) * f.unit;
        f.bytes = f.units * f.unit;
        f.kind = FOREIGN_EXT4;
        f.root = 2;
        if (f.table > f.bytes || f.groups > (f.bytes - f.table) / 32) { return FS_CORRUPT; }
        struct foreign_node root;
        r = ext_inode(&f, 2, &root);
        if (r == FS_OK && !root.directory) { r = FS_CORRUPT; }
    }
    if (r == FS_OK) { *out = f; }
    return r;
}

static enum fs_result
ext_block(const struct foreign_fs *f, const struct foreign_node *node, uint64_t logical, uint64_t *physical)
{
    unsigned char tree[4096];
    const unsigned char *p = node->extents;
    unsigned available = sizeof(node->extents), depth = u16(p + 6);
    if (depth > 4) { return FS_UNSUPPORTED; }
    for (;;) {
        unsigned entries = u16(p + 2), max = u16(p + 4);
        if (u16(p) != 0xf30a || u16(p + 6) != depth || entries > max || max > (available - 12) / 12) {
            return FS_CORRUPT;
        }
        const unsigned char *chosen = NULL;
        uint64_t prior = 0;
        for (unsigned i = 0; i < entries; ++i) {
            const unsigned char *entry = p + 12 + i * 12;
            uint64_t start = u32(entry);
            if (i && start <= prior) { return FS_CORRUPT; }
            prior = start;
            if (start <= logical) { chosen = entry; }
        }
        *physical = 0;
        if (!chosen) { return FS_OK; }
        if (!depth) {
            unsigned length = u16(chosen + 4), used = length > 32768 ? length - 32768 : length;
            uint64_t start = u32(chosen), base = u32(chosen + 8) | (uint64_t)u16(chosen + 6) << 32;
            if (!used || !base || base >= f->units || used > f->units - base) { return FS_CORRUPT; }
            if (length <= 32768 && logical - start < used) { *physical = base + logical - start; }
            return FS_OK;
        }
        uint64_t next = u32(chosen + 4) | (uint64_t)u16(chosen + 8) << 32;
        if (!next || next >= f->units) { return FS_CORRUPT; }
        enum fs_result r = fetch(f, next * f->unit, tree, f->unit);
        if (r != FS_OK) { return r; }
        p = tree;
        available = f->unit;
        --depth;
    }
}

static enum fs_result exfat_next(const struct foreign_fs *f, uint32_t cluster, uint32_t *next)
{
    unsigned char entry[4];
    if (cluster < 2 || cluster - 2 >= f->units) { return FS_CORRUPT; }
    enum fs_result r = fetch(f, f->table + (uint64_t)cluster * 4, entry, sizeof(entry));
    if (r != FS_OK) { return r; }
    *next = u32(entry);
    if (*next >= 0xfffffff8u) { return FS_NOT_FOUND; }
    return *next >= 2 && *next - 2 < f->units ? FS_OK : FS_CORRUPT;
}

static enum fs_result
node_read(const struct foreign_fs *f, const struct foreign_node *node, uint64_t at, void *out, size_t bytes)
{
    while (bytes) {
        uint64_t index = at / f->unit, physical = 0;
        size_t within = (size_t)(at % f->unit), chunk = f->unit - within;
        if (chunk > bytes) { chunk = bytes; }
        bool hole = false;
        if (f->kind == FOREIGN_EXT4) {
            enum fs_result r = ext_block(f, node, index, &physical);
            if (r != FS_OK) { return r; }
            hole = !physical;
            physical *= f->unit;
        } else {
            uint32_t cluster = node->first;
            if (index >= f->units || index > 32768 || cluster < 2 || cluster - 2 >= f->units) { return FS_CORRUPT; }
            if (node->contiguous) {
                if (index >= f->units - (cluster - 2)) { return FS_CORRUPT; }
                cluster += (uint32_t)index;
            } else {
                for (uint64_t i = 0; i < index; ++i) {
                    enum fs_result r = exfat_next(f, cluster, &cluster);
                    if (r != FS_OK) { return r; }
                }
            }
            physical = f->heap + (uint64_t)(cluster - 2) * f->unit;
        }
        size_t stored = at >= node->initialized ? 0
            : node->initialized - at < chunk    ? (size_t)(node->initialized - at)
                                                : chunk;
        if (!hole && stored) {
            enum fs_result r = fetch(f, physical + within, out, stored);
            if (r != FS_OK) { return r; }
        } else {
            stored = 0;
        }
        if (stored < chunk) { memset((unsigned char *)out + stored, 0, chunk - stored); }
        out = (unsigned char *)out + chunk;
        at += chunk;
        bytes -= chunk;
    }
    return FS_OK;
}

enum fs_result foreign_read_file(
    const struct foreign_fs *f, const struct foreign_node *node, uint64_t offset, void *out, size_t cap, size_t *count)
{
    if (!f || !node || !out || !count || f->kind < FOREIGN_EXT4 || f->kind > FOREIGN_EXFAT) { return FS_BAD_ARGUMENT; }
    *count = 0;
    if (node->directory) { return FS_IS_DIR; }
    if (offset >= node->bytes || !cap) { return FS_OK; }
    size_t bytes = node->bytes - offset < cap ? (size_t)(node->bytes - offset) : cap;
    enum fs_result r = node_read(f, node, offset, out, bytes);
    if (r == FS_OK) { *count = bytes; }
    return r == FS_NOT_FOUND ? FS_CORRUPT : r;
}

typedef bool (*visit_node)(const char *, const struct foreign_node *, void *);
static bool safe_name(const char *name, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) {
        if ((unsigned char)name[i] < 32 || name[i] == '/') { return false; }
    }
    return true;
}

static enum fs_result
ext_list(const struct foreign_fs *f, const struct foreign_node *dir, visit_node visit, void *context)
{
    for (uint64_t at = 0; at < dir->bytes;) {
        unsigned char h[8];
        char name[256];
        if (dir->bytes - at < sizeof(h)) { return FS_CORRUPT; }
        enum fs_result r = node_read(f, dir, at, h, sizeof(h));
        if (r != FS_OK) { return r; }
        unsigned length = u16(h + 4), chars = h[6];
        if (length < 8 || (length & 3) || length > dir->bytes - at || length > f->unit - at % f->unit ||
            chars > length - 8) {
            return FS_CORRUPT;
        }
        if (u32(h) && chars) {
            r = node_read(f, dir, at + 8, name, chars);
            if (r != FS_OK) { return r; }
            name[chars] = 0;
            if (!safe_name(name, chars)) { return FS_CORRUPT; }
            if (!(name[0] == '.' && (chars == 1 || (chars == 2 && name[1] == '.')))) {
                struct foreign_node node;
                r = ext_inode(f, u32(h), &node);
                if (r != FS_OK && r != FS_UNSUPPORTED) { return r; }
                if (r == FS_OK && !visit(name, &node, context)) { return FS_OK; }
            }
        }
        at += length;
    }
    return FS_OK;
}

static enum fs_result
exfat_list(const struct foreign_fs *f, const struct foreign_node *dir, visit_node visit, void *context)
{
    for (uint64_t at = 0; at + 32 <= dir->bytes;) {
        unsigned char series[19 * 32];
        enum fs_result r = node_read(f, dir, at, series, 32);
        if (r == FS_NOT_FOUND && dir->first == f->root && !dir->contiguous) { return FS_OK; }
        if (r != FS_OK || !series[0]) { return r; }
        if (series[0] != 0x85) {
            if ((series[0] & 0xe0) == 0x80 && series[0] != 0x81 && series[0] != 0x82 && series[0] != 0x83) {
                return FS_UNSUPPORTED;
            }
            at += 32;
            continue;
        }
        unsigned count = series[1] + 1;
        if (count < 3 || count > 19 || count * 32 > dir->bytes - at) { return FS_CORRUPT; }
        r = node_read(f, dir, at, series, count * 32);
        if (r != FS_OK) { return FS_CORRUPT; }
        uint16_t sum = 0;
        for (unsigned i = 0; i < count * 32; ++i) {
            if (i != 2 && i != 3) { sum = (uint16_t)(((sum >> 1) | (sum << 15)) + series[i]); }
        }
        const unsigned char *stream = series + 32;
        unsigned chars = stream[3];
        if (sum != u16(series + 2) || stream[0] != 0xc0 || (stream[1] & ~3u) || !chars ||
            count != 2 + (chars + 14) / 15) {
            return FS_CORRUPT;
        }
        char name[256];
        bool supported = true;
        for (unsigned i = 0; i < chars; ++i) {
            const unsigned char *entry = series + 64 + (i / 15) * 32;
            unsigned ch = u16(entry + 2 + 2 * (i % 15));
            if (entry[0] != 0xc1) { return FS_CORRUPT; }
            if (ch < 32 || ch > 126 || ch == '/' || ch == '\\') { supported = false; }
            name[i] = (char)ch;
        }
        name[chars] = 0;
        struct foreign_node node = {
            .bytes = u64(stream + 24),
            .initialized = u64(stream + 8),
            .first = u32(stream + 20),
            .directory = (u16(series + 4) & 16) != 0,
            .contiguous = (stream[1] & 2) != 0};
        if (node.initialized > node.bytes || node.bytes > f->bytes ||
            (node.bytes && (node.first < 2 || node.first - 2 >= f->units)) ||
            (node.directory && (!node.bytes || node.initialized != node.bytes))) {
            return FS_CORRUPT;
        }
        if (supported && !visit(name, &node, context)) { return FS_OK; }
        at += count * 32;
    }
    return FS_OK;
}

static enum fs_result walk(const struct foreign_fs *f, const struct foreign_node *dir, visit_node visit, void *context)
{
    if (!dir->directory) { return FS_NOT_DIR; }
    uint64_t limit = f->kind == FOREIGN_EXFAT ? 128u * f->unit : UINT64_C(16) * 1024 * 1024;
    if (dir->bytes > limit) { return FS_FILE_TOO_LARGE; }
    return f->kind == FOREIGN_EXT4 ? ext_list(f, dir, visit, context) : exfat_list(f, dir, visit, context);
}

struct lookup {
    const char *name;
    unsigned bytes;
    struct foreign_node *node;
    bool found, fold;
};
static unsigned lower(unsigned c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static bool find(const char *name, const struct foreign_node *node, void *context)
{
    struct lookup *pick = context;
    unsigned i = 0;
    while (name[i] && i < pick->bytes) {
        unsigned a = (unsigned char)name[i], b = (unsigned char)pick->name[i];
        if ((pick->fold ? lower(a) != lower(b) : a != b)) { return true; }
        ++i;
    }
    if (i != pick->bytes || name[i]) { return true; }
    *pick->node = *node;
    pick->found = true;
    return false;
}

enum fs_result foreign_lookup(const struct foreign_fs *f, const char *path, struct foreign_node *out)
{
    if (!f || !out || !path || !f->kind) { return FS_BAD_ARGUMENT; }
    uint64_t extent = f->units * f->unit;
    if (f->kind == FOREIGN_EXFAT && extent > 128u * f->unit) { extent = 128u * f->unit; }
    struct foreign_node node = {.first = f->root, .directory = true, .bytes = extent, .initialized = extent};
    if (f->kind == FOREIGN_EXT4) {
        enum fs_result r = ext_inode(f, f->root, &node);
        if (r != FS_OK) { return r; }
    }
    while (*path == '/') { ++path; }
    while (*path) {
        unsigned chars = 0;
        while (path[chars] && path[chars] != '/' && chars <= 255) { ++chars; }
        if (chars > 255) { return FS_PATH_TOO_LONG; }
        struct foreign_node result;
        struct lookup pick = {path, chars, &result, false, f->kind == FOREIGN_EXFAT};
        enum fs_result r = walk(f, &node, find, &pick);
        if (r != FS_OK) { return r; }
        if (!pick.found) { return FS_NOT_FOUND; }
        node = result;
        path += chars;
        while (*path == '/') { ++path; }
    }
    *out = node;
    return FS_OK;
}

struct listing {
    ramfs_emit emit;
    void *context;
};
static bool emit_node(const char *name, const struct foreign_node *node, void *context)
{
    struct listing *list = context;
    list->emit(name, node->directory, node->bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)node->bytes, list->context);
    return true;
}
enum fs_result foreign_list(const struct foreign_fs *f, const char *path, ramfs_emit emit, void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    struct foreign_node dir;
    enum fs_result r = foreign_lookup(f, path, &dir);
    struct listing list = {emit, context};
    return r == FS_OK ? walk(f, &dir, emit_node, &list) : r;
}
