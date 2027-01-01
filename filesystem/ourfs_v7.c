/* OurFS v7 physical redo journal and checked extent/inode volume engine.
 * Include private implementation units here so the kernel and host tools keep
 * a single build entry point and share the same sector layout and helpers. */
#include "ourfs_v7.h"
#include "sha256.h"
#include "compress.h"
#include <string.h>

static const unsigned char empty[OURFS_V7_SECTOR];

static uint64_t get64(const unsigned char *p)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) { n |= (uint64_t)p[i] << (8 * i); }
    return n;
}
static void put64(unsigned char *p, uint64_t n)
{
    for (unsigned i = 0; i < 8; ++i) { p[i] = (unsigned char)(n >> (8 * i)); }
}
static bool same(const unsigned char *a, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}
#include "ourfs_v7_journal.inc"

enum {
    V7_REGULAR = 1,
    V7_DIRECTORY = 2,
    V7_STAGED_REGULAR = 3,
    V7_STAGED_DIRECTORY = 4,
    V7_EXTENTS = 20,
    V7_CHECKED_ROW = 56,
    V7_INDEX_ROW = 48,
    V7_INDEX_HDR = 32,
    V7_BLOCK_BYTES = OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR
};
enum {
    INODE_MODE = 96,
    INODE_UID = 104,
    INODE_GID = 112,
    MODE_PRESENT = 01000,
    INODE_STAGE_ORIGIN = 120,
    INODE_STAGE_DONE = 128,
    INODE_STAGE_CURSOR = 136,
    INODE_RADIX = 144,
    INODE_NAME_NEXT = 152,
    INODE_SNAPSHOT = 160,
    INODE_QUOTA_NODES = 168,
    INODE_QUOTA_BLOCKS = 176,
    INODE_COMPRESSION_OFF = 184 /* Non-root inode; root uses its own layout. */
};
enum {
    ROOT_FREE_HINT = 40,
    ROOT_DELETE = 48,
    ROOT_EXT_EXTRA = 56,
    ROOT_DIR_INDEX = 72,
    ROOT_EXT_FOURTH = 80,
    ROOT_QUOTAS = 88,
    ROOT_STAGE_ROOT = 128,
    ROOT_STAGE_PARENT = 136,
    ROOT_STAGE_SOURCE = 144,
    ROOT_STAGE_CURSOR = 152,
    ROOT_EXT_COUNT = 160,
    ROOT_EXT_INDIRECT = 168,
    ROOT_EXT_DIRECT = 176,
    ROOT_DIRECT_EXT = (OURFS_V7_SECTOR - ROOT_EXT_DIRECT) / 8,
    IND_ENTRIES_PER_SEC = OURFS_V7_SECTOR / 8,
    IND_ENTRIES_MAX = OURFS_V7_BLOCK_SECTORS * IND_ENTRIES_PER_SEC,
    IND_GROUPS = 4,
    LARGE_INODES = 16752
};
enum { PARENT_ID_MASK = 0x7fffu, PARENT_STAGE_BIT = 0x8000u, PARENT_DIR_BIT = 0x10000u, PARENT_BYTES = 3 };
/* Bit 63 set prevents an index magic signature from ever matching a valid leaf next-block number. */
static const unsigned char idx_magic[8] = {'O', 'U', 'R', 'I', 'D', 'X', '7', 0x80};
_Static_assert(V7_INDEX_HDR + OURFS_V7_INDEX_ROWS * V7_INDEX_ROW <= OURFS_V7_SECTOR, "index node fits one sector");
_Static_assert(ROOT_EXT_DIRECT + ROOT_DIRECT_EXT * 8 == OURFS_V7_SECTOR, "root extension slots fill sector");
_Static_assert((unsigned)OURFS_V7_INODES <= (unsigned)PARENT_ID_MASK, "inode IDs fit parent reachability table");
_Static_assert((unsigned)LARGE_INODES <= (unsigned)PARENT_ID_MASK, "extended inode IDs fit parent reachability table");

static bool valid_range(uint64_t start, uint64_t count, uint64_t first, uint64_t end)
{ return count && start >= first && start < end && count <= end - start; }

static bool valid_features(uint64_t features)
{
    return !features ||
        ((features & OURFS_V7_CHECKED) &&
         (!(features & (OURFS_V7_COMPRESSED | OURFS_V7_WIDE_FILES)) || (features & OURFS_V7_PATH_COW)) &&
         !(features &
           ~(uint64_t)(OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX |
                       OURFS_V7_COMPRESSED | OURFS_V7_WIDE_FILES)));
}

static unsigned tree_max_level(const struct ourfs_v7_volume *v)
{ return v->features & OURFS_V7_WIDE_FILES ? OURFS_V7_WIDE_TREE_MAX_LEVEL : OURFS_V7_TREE_MAX_LEVEL; }

static uint64_t subtree_span(unsigned level)
{
    uint64_t span = OURFS_V7_LEAF_ROWS;
    for (unsigned i = 0; i < level; ++i) { span *= OURFS_V7_INDEX_ROWS; }
    return span;
}

static uint64_t block_lba(const struct ourfs_v7_volume *v, uint64_t block)
{ return v->first + block * OURFS_V7_BLOCK_SECTORS; }

static enum fs_result read_block(const struct ourfs_v7_volume *v, uint64_t block, unsigned char *sector)
{ return block_read(v->device, block_lba(v, block), sector) == BLOCK_OK ? FS_OK : FS_IO; }

static unsigned char *staged(struct ourfs_v7_mutation *work, uint64_t lba)
{
    for (unsigned i = 0; i < work->count; ++i) {
        if (work->edits[i].lba == lba) { return work->edits[i].bytes; }
    }
    return NULL;
}

static enum fs_result stage(struct ourfs_v7_mutation *work, uint64_t lba, const unsigned char *bytes)
{
    unsigned char *target = staged(work, lba);
    if (!target) {
        if (work->count == OURFS_V7_MUTATION_EDITS) { return FS_NO_SPACE; }
        struct ourfs_v7_edit *edit = &work->edits[work->count++];
        edit->lba = lba;
        target = edit->bytes;
    }
    memcpy(target, bytes, OURFS_V7_SECTOR);
    return FS_OK;
}

static enum fs_result
read_sector_staged(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, uint64_t lba, unsigned char *sector)
{
    unsigned char *latest = work ? staged(work, lba) : NULL;
    if (latest) {
        memcpy(sector, latest, OURFS_V7_SECTOR);
        return FS_OK;
    }
    return block_read(v->device, lba, sector) == BLOCK_OK ? FS_OK : FS_IO;
}

#include "ourfs_v7_inode_index.inc"

static enum fs_result
mark_inode_index(const struct ourfs_v7_volume *v, const unsigned char *root, unsigned ext, unsigned char *bits);

enum fs_result ourfs_v7_volume_open(struct ourfs_v7_volume *out, const struct block_device *device, uint64_t first)
{
    if (!out || !device || !device->capacity_known || first >= device->sectors) { return FS_BAD_ARGUMENT; }
    unsigned char super[OURFS_V7_SECTOR];
    if (block_read(device, first, super) != BLOCK_OK) { return FS_IO; }
    if (!same(super, (const unsigned char *)"OUROSFV7", 8)) { return FS_UNSUPPORTED; }
    struct ourfs_v7_volume v = {
        .device = device,
        .first = first,
        .blocks = get64(super + 8),
        .inodes = get64(super + 16),
        .bitmap = get64(super + 24),
        .data = get64(super + 32)};
    uint64_t inodes = get64(super + 40);
    const uint64_t bits_per_bitmap_block = OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR * 8;
    if (v.blocks < 4 || v.blocks > (device->sectors - first) / OURFS_V7_BLOCK_SECTORS || !inodes ||
        inodes > OURFS_V7_INODES || v.data >= v.blocks) {
        return FS_CORRUPT;
    }
    uint64_t bitmap_blocks = (v.blocks - 1) / bits_per_bitmap_block + 1;
    if (bitmap_blocks > UINT32_MAX || !valid_range(v.inodes, inodes, 1, v.data) ||
        !valid_range(v.bitmap, bitmap_blocks, 1, v.data) ||
        (v.inodes < v.bitmap + bitmap_blocks && v.bitmap < v.inodes + inodes)) {
        return FS_CORRUPT;
    }
    uint64_t journal = get64(super + 48), used = get64(super + 56);
    uint64_t features = get64(super + 64);
    if (!valid_features(features) || (features && used <= OURFS_V7_MUTATION_EDITS)) { return FS_UNSUPPORTED; }
    v.features = (unsigned)features;
    if (journal || used) {
        uint64_t end = (v.inodes < v.bitmap ? v.inodes : v.bitmap) * OURFS_V7_BLOCK_SECTORS;
        if (used < 2 || used > OURFS_V7_TX_MAX + 1 || !valid_range(journal, used, OURFS_V7_BLOCK_SECTORS, end)) {
            return FS_CORRUPT;
        }
        v.journal = (struct ourfs_v7_journal){
            .device = device,
            .start = first + journal,
            .home_first = first + end,
            .home_count = v.blocks * OURFS_V7_BLOCK_SECTORS - end,
            .log_sectors = (unsigned)used};
    }
    v.inode_count = (unsigned)inodes;
    v.bitmap_blocks = (unsigned)bitmap_blocks;
    *out = v;
    return FS_OK;
}

static unsigned extent_owner_bytes(const struct ourfs_v7_volume *v)
{ return v->features & OURFS_V7_WIDE_FILES ? 4 : 3; }

static size_t mark_capacity(const struct ourfs_v7_volume *v)
{
    uint64_t bytes = (v->blocks - 1) / 8 + 1;
    if (bytes > SIZE_MAX / 2) { return 0; }
    size_t bits = (size_t)bytes * (v->features & OURFS_V7_CHECKED ? 2 : 1);
    if (!(v->features & OURFS_V7_PATH_COW)) { return bits; }
    unsigned owner_bytes = extent_owner_bytes(v);
    return v->blocks <= (SIZE_MAX - bits) / owner_bytes ? bits + (size_t)v->blocks * owner_bytes : 0;
}

size_t ourfs_v7_workspace(const struct ourfs_v7_volume *v)
{
    if (!v || !v->blocks || !v->inode_count || v->inode_count > OURFS_V7_INODES) { return 0; }
    size_t marks = mark_capacity(v);
    unsigned total = ourfs_v7_total_inodes(v);
    if (!marks || !total || total > LARGE_INODES || marks > SIZE_MAX - total * PARENT_BYTES) { return 0; }
    return marks + total * PARENT_BYTES;
}

static bool has_bit(const unsigned char *bits, uint64_t position)
{ return (bits[position / 8] & (1u << (position % 8))) != 0; }

static bool set_bit(unsigned char *bits, uint64_t position)
{
    unsigned char *cell = &bits[position / 8], mask = (unsigned char)(1u << (position % 8));
    if (*cell & mask) { return false; }
    *cell |= mask;
    return true;
}

static enum fs_result
mark_inode_index(const struct ourfs_v7_volume *v, const unsigned char *root, unsigned ext, unsigned char *bits)
{
    for (unsigned i = 0; i < ROOT_DIRECT_EXT; ++i) {
        uint64_t block = get64(root + ROOT_EXT_DIRECT + i * 8);
        if (i < ext ? (block < v->data || block >= v->blocks || !set_bit(bits, block)) : block != 0) {
            return FS_CORRUPT;
        }
    }
    unsigned groups = v->features & OURFS_V7_LARGE_INDEX ? IND_GROUPS : 1;
    for (unsigned group = 0; group < groups; ++group) {
        unsigned first = ROOT_DIRECT_EXT + group * IND_ENTRIES_MAX;
        uint64_t ind = get64(root + indirect_field(group));
        if (ext <= first) {
            if (ind) { return FS_CORRUPT; }
            continue;
        }
        if (ind < v->data || ind >= v->blocks || !set_bit(bits, ind)) { return FS_CORRUPT; }
        for (unsigned s = 0; s < OURFS_V7_BLOCK_SECTORS; ++s) {
            unsigned char row[OURFS_V7_SECTOR];
            if (block_read(v->device, block_lba(v, ind) + s, row) != BLOCK_OK) { return FS_IO; }
            for (unsigned i = 0; i < IND_ENTRIES_PER_SEC; ++i) {
                uint64_t block = get64(row + i * 8);
                if (first + s * IND_ENTRIES_PER_SEC + i < ext
                        ? (block < v->data || block >= v->blocks || !set_bit(bits, block))
                        : block != 0) {
                    return FS_CORRUPT;
                }
            }
        }
    }
    return FS_OK;
}

enum fs_result ourfs_v7_space_info(const struct ourfs_v7_volume *v, struct ourfs_v7_space *info)
{
    if (!v || !v->device || !info || !v->blocks) { return FS_BAD_ARGUMENT; }
    const uint64_t span = OURFS_V7_SECTOR * 8;
    unsigned char sector[OURFS_V7_SECTOR];
    uint64_t allocated = 0;
    for (uint64_t first = 0; first < v->blocks; first += span) {
        if (block_read(v->device, block_lba(v, v->bitmap) + first / span, sector) != BLOCK_OK) { return FS_IO; }
        uint64_t count = v->blocks - first < span ? v->blocks - first : span;
        for (uint64_t i = 0; i < count; ++i) {
            bool used = has_bit(sector, i);
            if (!used && first + i < v->data) { return FS_CORRUPT; }
            allocated += used;
        }
    }
    *info = (struct ourfs_v7_space){v->blocks, v->data, allocated - v->data, v->blocks - allocated};
    return FS_OK;
}

enum fs_result ourfs_v7_trim(const struct ourfs_v7_volume *v, uint64_t *cursor, unsigned budget, uint64_t *discarded)
{
    if (!v || !v->device || !cursor || !discarded || !budget || budget > 4096 || *cursor > v->blocks) {
        return FS_BAD_ARGUMENT;
    }
    *discarded = 0;
    if (!v->device->discard) { return FS_UNSUPPORTED; }
    bool pending;
    enum fs_result r = ourfs_v7_check(&v->journal, &pending);
    if (r != FS_OK || pending) { return r != FS_OK ? r : FS_BUSY; }
    unsigned char root[512];
    if (read_block(v, v->inodes, root) != FS_OK) { return FS_IO; }
    if (get64(root + ROOT_STAGE_ROOT)) { return FS_BUSY; }
    uint64_t at = *cursor < v->data ? v->data : *cursor;
    uint64_t end = at + (v->blocks - at < budget ? v->blocks - at : budget);
    uint64_t run = at;
    unsigned length = 0;
    unsigned char bitmap[512];
    uint64_t loaded = UINT64_MAX;
    for (; at <= end; ++at) {
        bool free = false;
        if (at < end) {
            uint64_t sector = at / 4096;
            if (sector != loaded) {
                if (block_read(v->device, block_lba(v, v->bitmap) + sector, bitmap) != BLOCK_OK) { return FS_IO; }
                loaded = sector;
            }
            free = !has_bit(bitmap, at % 4096);
        }
        if (length && (!free || length == 128)) {
            enum block_result result = block_discard(v->device, block_lba(v, run), length * OURFS_V7_BLOCK_SECTORS);
            if (result != BLOCK_OK) { return result == BLOCK_UNSUPPORTED ? FS_UNSUPPORTED : FS_IO; }
            *discarded += length;
            length = 0;
        }
        if (free) {
            if (!length) { run = at; }
            ++length;
        }
    }
    *cursor = end;
    return FS_OK;
}

enum { V7_LOGICAL_BITS = 16, V7_WIDE_LOGICAL_BITS = 21, V7_DATA_TAG = 8 };
_Static_assert(OURFS_V7_WRITE_MAX / V7_BLOCK_BYTES <= 1u << V7_LOGICAL_BITS, "shared extent identity");
_Static_assert(OURFS_V7_WIDE_WRITE_MAX / V7_BLOCK_BYTES <= 1u << V7_WIDE_LOGICAL_BITS, "wide shared extent identity");
_Static_assert(OURFS_V7_WIDE_TREE_MAX_LEVEL + 1 < V7_DATA_TAG, "shared extent tag");

struct extent_marks {
    unsigned char *bits, *roots, *owners;
    ourfs_v7_block_emit emit;
    void *context;
    unsigned inode, owner_bytes, logical_bits;
};
static enum fs_result check_quotas(const struct ourfs_v7_volume *, struct ourfs_v7_mutation *);

static struct extent_marks extent_marks(const struct ourfs_v7_volume *v, unsigned char *bits)
{
    size_t bytes = (size_t)((v->blocks - 1) / 8 + 1);
    return (struct extent_marks){
        .bits = bits,
        .roots = v->features & OURFS_V7_CHECKED ? bits + bytes : NULL,
        .owners = v->features & OURFS_V7_PATH_COW ? bits + bytes * 2 : NULL,
        .owner_bytes = extent_owner_bytes(v),
        .logical_bits = v->features & OURFS_V7_WIDE_FILES ? V7_WIDE_LOGICAL_BITS : V7_LOGICAL_BITS,
    };
}

/* A ref may be shared across roots at the same logical coordinate and role.
 * Sorted child ranges and decreasing levels make a duplicate coordinate
 * within one file invalid. Reserved metadata has no extent identity. */
static bool
mark_extent(struct extent_marks marks, uint64_t physical, uint64_t logical, unsigned tag, bool legacy_shared)
{
    if (marks.emit) {
        marks.emit(marks.inode, physical, logical, tag == V7_DATA_TAG, marks.context);
        return true;
    }
    if (!marks.owners) { return legacy_shared || set_bit(marks.bits, physical); }
    if (logical >= 1u << marks.logical_bits) { return false; }
    unsigned identity = (tag << marks.logical_bits) | (unsigned)logical;
    unsigned char *owner = marks.owners + physical * marks.owner_bytes;
    if (!set_bit(marks.bits, physical)) {
        unsigned previous = 0;
        for (unsigned i = 0; i < marks.owner_bytes; ++i) { previous |= (unsigned)owner[i] << (i * 8); }
        return previous == identity;
    }
    for (unsigned i = 0; i < marks.owner_bytes; ++i) { owner[i] = (unsigned char)(identity >> (i * 8)); }
    return true;
}

#include "ourfs_v7_extent_read.inc"

enum fs_result ourfs_v7_inspect(
    const struct ourfs_v7_volume *v, unsigned only, ourfs_v7_block_emit emit, void *context, unsigned *failed_inode)
{
    unsigned last = ourfs_v7_total_inodes(v);
    if (!last || only > last || !emit || !failed_inode) { return FS_BAD_ARGUMENT; }
    for (unsigned id = only ? only : 1; id <= (only ? only : last); ++id) {
        unsigned char inode[512];
        *failed_inode = id;
        enum fs_result r = inode_at(v, id, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode), size = get64(inode + 16);
        if (kind != V7_REGULAR && kind != V7_STAGED_REGULAR) { continue; }
        struct extent_marks marks = {.emit = emit, .context = context, .inode = id};
        r = file_extents(
            v, marks, get64(inode + 24), size / V7_BLOCK_BYTES + (size % V7_BLOCK_BYTES != 0),
            get64(inode + INODE_RADIX));
        if (r != FS_OK) { return r; }
    }
    *failed_inode = 0;
    return FS_OK;
}

enum fs_result ourfs_v7_inode_info(const struct ourfs_v7_volume *v, unsigned id, struct ourfs_v7_inode_info *out)
{
    unsigned char inode[512];
    enum fs_result r = inode_at(v, id, inode);
    if (r != FS_OK) { return r; }
    *out = (struct ourfs_v7_inode_info){
        .parent = get64(inode + 8),
        .present = get64(inode) != 0,
        .snapshot = get64(inode + INODE_SNAPSHOT) == 1,
        .detached = get64(inode) == V7_STAGED_DIRECTORY || get64(inode) == V7_STAGED_REGULAR};
    if (id == 1) {
        out->pending = get64(inode + ROOT_DELETE);
        out->stage = get64(inode + ROOT_STAGE_ROOT);
    } else {
        memcpy(out->name, inode + 32, 64);
        out->name[63] = 0;
    }
    return FS_OK;
}

static bool entry_name(const unsigned char *name)
{
    unsigned n = 0;
    while (n < 64 && name[n]) {
        if (name[n] < ' ' || name[n] > '~' || name[n] == '/') { return false; }
        ++n;
    }
    return n && n < 64 && !(name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')));
}

static unsigned parent_at(const unsigned char *parents, unsigned inode)
{
    const unsigned char *entry = parents + PARENT_BYTES * (inode - 1);
    return (unsigned)entry[0] | ((unsigned)entry[1] << 8) | ((unsigned)entry[2] << 16);
}

static void set_parent_entry(unsigned char *parents, unsigned inode, unsigned value)
{
    unsigned char *entry = parents + PARENT_BYTES * (inode - 1);
    entry[0] = (unsigned char)value;
    entry[1] = (unsigned char)(value >> 8);
    entry[2] = (unsigned char)(value >> 16);
}

static bool owner_fields_valid(const struct ourfs_v7_volume *v, const unsigned char *inode)
{
    uint64_t mode = get64(inode + INODE_MODE), uid = get64(inode + INODE_UID), gid = get64(inode + INODE_GID);
    if (!mode) { return !uid && !gid; }
    return (v->features & OURFS_V7_OWNERS) && (mode & MODE_PRESENT) && !(mode & ~(uint64_t)(MODE_PRESENT | 0777)) &&
        uid <= UINT32_MAX && gid <= UINT32_MAX;
}

static unsigned inode_mode(const unsigned char *inode)
{
    uint64_t stored = get64(inode + INODE_MODE);
    return stored ? (unsigned)(stored & 0777) : get64(inode) == V7_DIRECTORY ? 0777 : 0666;
}

static bool allows(const struct ourfs_v7_volume *v, const unsigned char *inode, unsigned bits)
{
    if (!v->uid || !(v->features & OURFS_V7_OWNERS)) { return true; }
    unsigned shift = v->uid == get64(inode + INODE_UID) ? 0 : v->gid == get64(inode + INODE_GID) ? 3 : 6;
    unsigned requested = bits >> shift;
    return (inode_mode(inode) & requested) == requested;
}

enum { NAME_BUCKETS = V7_BLOCK_BYTES / 2, NAME_BUCKETS_PER_SECTOR = OURFS_V7_SECTOR / 2 };

#include "ourfs_v7_directory_index.inc"

enum fs_result ourfs_v7_validate(const struct ourfs_v7_volume *v, void *workspace, size_t capacity)
{
    if (!v || !v->device || !workspace) { return FS_BAD_ARGUMENT; }
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v, v->inodes, root) != FS_OK) { return FS_IO; }
    if (!same(root + INODE_STAGE_ORIGIN, empty, 8) ||
        ((v->features & OURFS_V7_LARGE_INDEX) && get64(root + ROOT_DELETE)) || get64(root + ROOT_STAGE_ROOT) ||
        get64(root + ROOT_STAGE_PARENT) || get64(root + ROOT_STAGE_SOURCE) || get64(root + ROOT_STAGE_CURSOR)) {
        return FS_CORRUPT;
    }
    uint64_t ext_blocks = get64(root + ROOT_EXT_COUNT);
    if (ext_blocks > max_ext_blocks(v)) { return FS_CORRUPT; }
    unsigned total = v->inode_count + (unsigned)ext_blocks * OURFS_V7_INODE_EXT_SLOTS;
    size_t bytes = (size_t)((v->blocks - 1) / 8 + 1);
    size_t mark_bytes = mark_capacity(v);
    if (!mark_bytes || mark_bytes > SIZE_MAX - total * PARENT_BYTES) { return FS_NO_SPACE; }
    size_t required = mark_bytes + total * PARENT_BYTES;
    if (!required || capacity < required) { return FS_NO_SPACE; }

    unsigned char *bits = workspace;
    struct extent_marks marks = extent_marks(v, bits);
    unsigned char *parents = bits + mark_bytes;
    memset(bits, 0, required);
    for (uint64_t i = 0; i < v->data; ++i) { (void)set_bit(bits, i); }

    enum fs_result index_status = mark_inode_index(v, root, (unsigned)ext_blocks, bits);
    if (index_status != FS_OK) { return index_status; }
    bool indexed = (v->features & OURFS_V7_LARGE_INDEX) != 0;
    uint64_t names = indexed ? get64(root + ROOT_DIR_INDEX) : 0;
    if (names && (names < v->data || names >= v->blocks || !set_bit(bits, names))) { return FS_CORRUPT; }
    unsigned entries = 0;

    for (unsigned n = 1; n <= total; ++n) {
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r = inode_at(v, n, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode), parent = get64(inode + 8), length = get64(inode + 16), extent = get64(inode + 24);
        if (!kind && n != 1) {
            if (!same(inode, empty, sizeof(inode))) { return FS_CORRUPT; }
            continue;
        }
        if (n > 1 && (v->features & OURFS_V7_COMPRESSED) && get64(inode + INODE_COMPRESSION_OFF) > 1) {
            return FS_CORRUPT;
        }
        if (n > 1 && kind == V7_STAGED_REGULAR && !parent && same(inode + 32, empty, 64)) {
            if (!owner_fields_valid(v, inode)) { return FS_CORRUPT; }
            enum fs_result r = file_extents(
                v, marks, extent, length ? (length - 1) / V7_BLOCK_BYTES + 1 : 0, get64(inode + INODE_RADIX));
            if (r != FS_OK) { return r; }
            continue;
        }
        if ((kind != V7_REGULAR && kind != V7_DIRECTORY) || !owner_fields_valid(v, inode) ||
            (n == 1 ? kind != V7_DIRECTORY || parent != 1 || inode[32]
                    : !parent || parent > total || parent == n || !entry_name(inode + 32)) ||
            (kind == V7_DIRECTORY && (length || extent))) {
            return FS_CORRUPT;
        }
        if (n > 1 && indexed) {
            unsigned char found[OURFS_V7_SECTOR];
            unsigned id;
            r = indexed_child(v, (unsigned)parent, inode + 32, name_length(inode + 32), &id, found);
            if (r != FS_OK || id != n) { return r == FS_IO ? r : FS_CORRUPT; }
            ++entries;
        } else if (n > 1) {
            unsigned char previous[OURFS_V7_SECTOR];
            for (unsigned i = 2; i < n; ++i) {
                if ((parent_at(parents, i) & PARENT_ID_MASK) != parent) { continue; }
                r = inode_at(v, i, previous);
                if (r != FS_OK) { return r; }
                for (unsigned k = 0; k < 64; ++k) {
                    if (inode[32 + k] != previous[32 + k]) { break; }
                    if (!inode[32 + k]) { return FS_CORRUPT; }
                }
            }
        }
        set_parent_entry(parents, n, (unsigned)parent | (kind == V7_DIRECTORY ? PARENT_DIR_BIT : 0));
        uint64_t file_blocks = length ? (length - 1) / V7_BLOCK_BYTES + 1 : 0;
        r = file_extents(v, marks, extent, file_blocks, get64(inode + INODE_RADIX));
        if (r != FS_OK) { return r; }
    }
    if (indexed) {
        enum fs_result r = validate_names(v, names, parents, total, entries);
        if (r != FS_OK) { return r; }
    }
    for (unsigned n = 2; n <= total; ++n) {
        unsigned parent = parent_at(parents, n);
        for (unsigned depth = 0; parent && (parent & PARENT_ID_MASK) != 1; ++depth) {
            parent = parent_at(parents, parent & PARENT_ID_MASK);
            if (!(parent & PARENT_DIR_BIT) || depth >= total) { return FS_CORRUPT; }
        }
    }
    for (uint64_t i = 0; i < (uint64_t)v->bitmap_blocks * OURFS_V7_BLOCK_SECTORS; ++i) {
        unsigned char sector[OURFS_V7_SECTOR];
        if (block_read(v->device, v->first + v->bitmap * OURFS_V7_BLOCK_SECTORS + i, sector) != BLOCK_OK) {
            return FS_IO;
        }
        uint64_t offset = i * OURFS_V7_SECTOR;
        size_t remaining = offset < bytes ? bytes - (size_t)offset : 0;
        if (remaining > sizeof(sector)) { remaining = sizeof(sector); }
        if ((remaining && !same(sector, bits + offset, remaining)) ||
            !same(sector + remaining, empty, sizeof(sector) - remaining)) {
            return FS_CORRUPT;
        }
    }
    enum fs_result quotas = check_quotas(v, NULL);
    return quotas == FS_NO_SPACE ? FS_CORRUPT : quotas;
}

static enum fs_result lookup(const struct ourfs_v7_volume *v, const char *path, unsigned *id, unsigned char *inode)
{
    if (!v || !v->inode_count || !path || *path != '/') { return FS_BAD_ARGUMENT; }
    unsigned total = ourfs_v7_total_inodes(v);
    unsigned parent = 1;
    enum fs_result r = inode_at(v, 1, inode);
    if (r != FS_OK) { return r; }
    while (*path) {
        while (*path == '/') { ++path; }
        if (!*path) { break; }
        if (get64(inode) != V7_DIRECTORY) { return FS_NOT_DIR; }
        if (!allows(v, inode, 0100)) { return FS_ACCESS; }
        const char *begin = path;
        unsigned bytes = 0;
        while (*path && *path != '/') {
            ++path;
            ++bytes;
        }
        if (bytes >= 64) { return FS_NAME_TOO_LONG; }
        if (v->features & OURFS_V7_LARGE_INDEX) {
            r = indexed_child(v, parent, (const unsigned char *)begin, bytes, &parent, inode);
            if (r != FS_OK) { return r; }
            continue;
        }
        unsigned child = 2;
        for (; child <= total; ++child) {
            r = inode_at(v, child, inode);
            if (r != FS_OK) { return r; }
            uint64_t kind = get64(inode);
            if ((kind == V7_REGULAR || kind == V7_DIRECTORY) && get64(inode + 8) == parent && !inode[32 + bytes] &&
                same(inode + 32, (const unsigned char *)begin, bytes)) {
                break;
            }
        }
        if (child > total) { return FS_NOT_FOUND; }
        parent = child;
    }
    *id = parent;
    return FS_OK;
}

enum fs_result ourfs_v7_stat(const struct ourfs_v7_volume *v, const char *path, bool *directory, uint64_t *bytes)
{
    if (!directory || !bytes) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, &id, inode);
    if (r == FS_OK) {
        *directory = get64(inode) == V7_DIRECTORY;
        *bytes = get64(inode + 16);
    }
    return r;
}

enum fs_result ourfs_v7_metadata(const struct ourfs_v7_volume *v, const char *path, struct fs_metadata *info)
{
    if (!info) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    *info = (struct fs_metadata){
        .inode = id,
        .bytes = get64(inode + 16),
        .links = 1,
        .mode = inode_mode(inode) | (get64(inode) == V7_DIRECTORY ? FS_MODE_DIR : FS_MODE_FILE),
        .uid = (uint32_t)get64(inode + INODE_UID),
        .gid = (uint32_t)get64(inode + INODE_GID)};
    return FS_OK;
}

enum fs_result ourfs_v7_list(const struct ourfs_v7_volume *v, const char *path, ramfs_emit emit, void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_DIRECTORY) {
        emit((const char *)inode + 32, false, (size_t)get64(inode + 16), context);
        return FS_OK;
    }
    if (!allows(v, inode, 0400)) { return FS_ACCESS; }
    unsigned total = ourfs_v7_total_inodes(v);
    for (unsigned number = 2; number <= total; ++number) {
        r = inode_at(v, number, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode);
        if ((kind == V7_REGULAR || kind == V7_DIRECTORY) && get64(inode + 8) == id) {
            if (!entry_name(inode + 32)) { return FS_CORRUPT; }
            emit((const char *)inode + 32, kind == V7_DIRECTORY, (size_t)get64(inode + 16), context);
        }
    }
    return FS_OK;
}

enum fs_result
ourfs_v7_next(const struct ourfs_v7_volume *v, const char *path, unsigned *cursor, ramfs_emit emit, void *context)
{
    if (!cursor || !emit) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_DIRECTORY) { return FS_NOT_DIR; }
    if (!allows(v, inode, 0400)) { return FS_ACCESS; }
    unsigned total = ourfs_v7_total_inodes(v);
    for (unsigned n = *cursor < 2 ? 2 : *cursor; n <= total; ++n) {
        r = inode_at(v, n, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode);
        if ((kind == V7_REGULAR || kind == V7_DIRECTORY) && get64(inode + 8) == id) {
            if (!entry_name(inode + 32)) { return FS_CORRUPT; }
            *cursor = n + 1;
            emit((const char *)inode + 32, kind == V7_DIRECTORY, (size_t)get64(inode + 16), context);
            return FS_OK;
        }
    }
    return FS_NOT_FOUND;
}

enum fs_result ourfs_v7_dir_page(
    const struct ourfs_v7_volume *v, const char *path, unsigned *cursor, unsigned limit, bool *done, ramfs_emit emit,
    void *context)
{
    if (!cursor || !done || !emit || !limit || limit > 1024) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result result = lookup(v, path, &id, inode);
    if (result != FS_OK) { return result; }
    if (get64(inode) != V7_DIRECTORY) { return FS_NOT_DIR; }
    if (!allows(v, inode, 0400)) { return FS_ACCESS; }
    unsigned total = ourfs_v7_total_inodes(v), n = *cursor < 2 ? 2 : *cursor;
    for (; n <= total && limit; --limit, ++n) {
        result = inode_at(v, n, inode);
        if (result != FS_OK) { return result; }
        uint64_t kind = get64(inode);
        if ((kind == V7_REGULAR || kind == V7_DIRECTORY) && get64(inode + 8) == id) {
            if (!entry_name(inode + 32)) { return FS_CORRUPT; }
            emit((const char *)inode + 32, kind == V7_DIRECTORY, (size_t)get64(inode + 16), context);
        }
    }
    *cursor = n;
    *done = n > total;
    return FS_OK;
}

static enum fs_result read_leaf_sector(
    const struct ourfs_v7_volume *v, const unsigned char *leaf, uint64_t min_logical, uint64_t max_end, bool in_tree,
    uint64_t file_blocks, uint64_t length, uint64_t offset, size_t bytes, unsigned char *output, uint64_t *prior_inout,
    bool *done_out, bool *allocated, uint64_t *failed_block)
{
    if (same(leaf, idx_magic, sizeof(idx_magic))) { return FS_CORRUPT; }
    if (in_tree && get64(leaf) != 0) { return FS_CORRUPT; }
    uint64_t entries = get64(leaf + 8);
    bool checked = (v->features & OURFS_V7_CHECKED) != 0;
    unsigned step = checked ? V7_CHECKED_ROW : 24;
    if (!entries || entries > (checked ? OURFS_V7_LEAF_ROWS : V7_EXTENTS)) { return FS_CORRUPT; }
    uint64_t prior = in_tree ? min_logical : *prior_inout;
    for (unsigned i = 0; i < entries; ++i) {
        const unsigned char *row = leaf + 16 + step * i;
        uint64_t logical = get64(row), physical = get64(row + 8), span = get64(row + 16);
        if (in_tree && !i && logical != min_logical) { return FS_CORRUPT; }
        if (!valid_range(logical, span, prior, max_end) || !valid_range(physical, span, v->data, v->blocks) ||
            (checked && span != 1)) {
            return FS_CORRUPT;
        }
        prior = logical + span;
        if (logical > (offset + bytes - 1) / V7_BLOCK_BYTES) {
            if (done_out) { *done_out = true; }
            *prior_inout = prior;
            return FS_OK;
        }
        if (prior <= offset / V7_BLOCK_BYTES) { continue; }
        uint64_t first = logical * V7_BLOCK_BYTES;
        uint64_t at = offset > first ? offset : first;
        uint64_t end = prior == file_blocks ? length : prior * V7_BLOCK_BYTES;
        if (end > offset + bytes) { end = offset + bytes; }
        if (allocated) { *allocated = true; }
        if (checked) {
            enum fs_result r = checked_block_slice(v, physical, row + 24, true, first, at, end, output, offset);
            if (r != FS_OK) {
                if (failed_block) { *failed_block = physical; }
                return r;
            }
            continue;
        }
        uint64_t sec_at = at;
        while (sec_at < end) {
            unsigned char sector[OURFS_V7_SECTOR];
            uint64_t relative = sec_at - first;
            unsigned within = (unsigned)(relative % OURFS_V7_SECTOR);
            size_t n = OURFS_V7_SECTOR - within;
            if (n > end - sec_at) { n = (size_t)(end - sec_at); }
            if (block_read(v->device, block_lba(v, physical) + relative / OURFS_V7_SECTOR, sector) != BLOCK_OK) {
                if (failed_block) { *failed_block = physical; }
                return FS_IO;
            }
            memcpy(output + (size_t)(sec_at - offset), sector + within, n);
            sec_at += n;
        }
    }
    *prior_inout = prior;
    return FS_OK;
}

static enum fs_result read_index_tree(
    const struct ourfs_v7_volume *v, const unsigned char *sector, uint64_t file_blocks, uint64_t length,
    uint64_t offset, size_t bytes, unsigned char *output, uint64_t expected_first, uint64_t max_end, bool check_first,
    uint64_t expected_level, bool check_level, bool *allocated, uint64_t *failed_block)
{
    unsigned level = 0, count = 0;
    enum fs_result r = parse_index_header(
        v, sector, expected_first, max_end, check_first, expected_level, check_level, &level, &count);
    if (r != FS_OK) { return r; }
    bool checked = (v->features & OURFS_V7_CHECKED) != 0;
    uint64_t req_first = offset / V7_BLOCK_BYTES, req_last = (offset + bytes - 1) / V7_BLOCK_BYTES;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *row = sector + V7_INDEX_HDR + i * V7_INDEX_ROW;
        uint64_t c_first = get64(row), c_blk = get64(row + 8);
        uint64_t c_end = i + 1 < count ? get64(row + V7_INDEX_ROW) : max_end;
        if (c_end <= req_first || c_first > req_last) { continue; }
        unsigned char child[OURFS_V7_SECTOR];
        if (read_block(v, c_blk, child) != FS_OK) {
            if (failed_block) { *failed_block = c_blk; }
            return FS_IO;
        }
        if (checked) {
            unsigned char dig[32];
            hash_sector(child, dig);
            if (!same(dig, row + 16, sizeof(dig))) {
                if (failed_block) { *failed_block = c_blk; }
                return FS_CORRUPT;
            }
        }
        if (level == 1) {
            uint64_t ignored = c_first;
            bool done = false;
            r = read_leaf_sector(
                v, child, c_first, c_end, true, file_blocks, length, offset, bytes, output, &ignored, &done, allocated,
                failed_block);
            if (r != FS_OK && failed_block && !*failed_block) { *failed_block = c_blk; }
        } else {
            r = read_index_tree(
                v, child, file_blocks, length, offset, bytes, output, c_first, c_end, true, level - 1, true, allocated,
                failed_block);
            if (r != FS_OK && failed_block && !*failed_block) { *failed_block = c_blk; }
        }
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

enum fs_result ourfs_v7_file_id(const struct ourfs_v7_volume *v, const char *path, unsigned *id)
{
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, id, inode);
    return r == FS_OK && get64(inode) != V7_REGULAR ? FS_IS_DIR : r;
}

static enum fs_result read_file_inode(
    const struct ourfs_v7_volume *v, const unsigned char *inode, uint64_t offset, void *buffer, size_t capacity,
    size_t *count, bool *allocated, uint64_t *failed_block)
{
    if (allocated) { *allocated = false; }
    if (!count || (capacity && !buffer)) { return FS_BAD_ARGUMENT; }
    *count = 0;
    if (get64(inode) != V7_REGULAR && get64(inode) != V7_STAGED_REGULAR) { return FS_IS_DIR; }
    enum fs_result r = FS_OK;
    uint64_t length = get64(inode + 16), extent = get64(inode + 24);
    if (offset >= length || !capacity) { return FS_OK; }
    size_t bytes = length - offset < capacity ? (size_t)(length - offset) : capacity;
    unsigned char *output = buffer;
    memset(output, 0, bytes);
    if (failed_block) { *failed_block = 0; }
    if (!extent) {
        *count = bytes;
        return FS_OK;
    }
    if (extent < v->data || extent >= v->blocks) {
        if (failed_block) { *failed_block = extent; }
        return FS_CORRUPT;
    }
    uint64_t file_blocks = (length - 1) / V7_BLOCK_BYTES + 1;
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v, extent, root) != FS_OK) {
        if (failed_block) { *failed_block = extent; }
        return FS_IO;
    }
    if (same(root, idx_magic, sizeof(idx_magic))) {
        r = read_index_tree(
            v, root, file_blocks, length, offset, bytes, output, 0, file_blocks, false, 0, false, allocated,
            failed_block);
        if (r != FS_OK && failed_block && !*failed_block) { *failed_block = extent; }
    } else {
        uint64_t prior = 0, walked = 0;
        bool done = false;
        for (;;) {
            if (++walked > v->blocks) {
                if (failed_block && !*failed_block) { *failed_block = extent; }
                r = FS_CORRUPT;
                break;
            }
            r = read_leaf_sector(
                v, root, 0, file_blocks, false, file_blocks, length, offset, bytes, output, &prior, &done, allocated,
                failed_block);
            if (r != FS_OK || done) {
                if (r != FS_OK && failed_block && !*failed_block) { *failed_block = extent; }
                break;
            }
            extent = get64(root);
            if (!extent) { break; }
            if (extent < v->data || extent >= v->blocks) {
                if (failed_block) { *failed_block = extent; }
                r = FS_CORRUPT;
                break;
            }
            if (read_block(v, extent, root) != FS_OK) {
                if (failed_block) { *failed_block = extent; }
                r = FS_IO;
                break;
            }
        }
    }
    if (r != FS_OK) {
        memset(output, 0, bytes);
        return r;
    }
    *count = bytes;
    return FS_OK;
}

enum fs_result ourfs_v7_read(
    const struct ourfs_v7_volume *v, const char *path, uint64_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (!count || (capacity && !buffer)) { return FS_BAD_ARGUMENT; }
    *count = 0;
    unsigned char inode[OURFS_V7_SECTOR];
    unsigned id;
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (!allows(v, inode, 0400)) { return FS_ACCESS; }
    return read_file_inode(v, inode, offset, buffer, capacity, count, NULL, NULL);
}

enum fs_result ourfs_v7_read_inode(
    const struct ourfs_v7_volume *v, unsigned id, uint64_t offset, void *buffer, size_t capacity, size_t *count)
{
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = inode_at(v, id, inode);
    return r == FS_OK ? read_file_inode(v, inode, offset, buffer, capacity, count, NULL, NULL) : r;
}

enum fs_result ourfs_v7_read_block(
    const struct ourfs_v7_volume *v, unsigned id, uint64_t offset, void *buffer, size_t *count, bool *allocated)
{
    if (offset % V7_BLOCK_BYTES || !allocated || !buffer) { return FS_BAD_ARGUMENT; }
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result result = inode_at(v, id, inode);
    return result == FS_OK ? read_file_inode(v, inode, offset, buffer, V7_BLOCK_BYTES, count, allocated, NULL) : result;
}

#include "ourfs_v7_scrub.inc"

static enum fs_result mutation_begin(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    if (!v || !work || !v->device) { return FS_BAD_ARGUMENT; }
    if (!(v->features & OURFS_V7_CHECKED) || !v->device->write || !v->device->flush) { return FS_READ_ONLY; }
    bool pending;
    enum fs_result r = ourfs_v7_check(&v->journal, &pending);
    if (r != FS_OK) { return r; }
    if (pending) { return FS_BUSY; }
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v, v->inodes, root) != FS_OK) { return FS_IO; }
    if (get64(root + ROOT_STAGE_ROOT) || get64(root + ROOT_STAGE_PARENT) || get64(root + ROOT_STAGE_SOURCE) ||
        get64(root + ROOT_STAGE_CURSOR)) {
        return FS_CORRUPT;
    }
    work->count = 0;
    work->allocation_next = v->data;
    work->released = false;
    work->quotas_enabled = get64(root + ROOT_QUOTAS) != 0;
    work->peer_owner = 0;
    return FS_OK;
}

#include "ourfs_v7_inode_allocation.inc"

#include "ourfs_v7_directory_edit.inc"

static uint64_t extent_first(const unsigned char *sector, unsigned level)
{ return get64(sector + (level ? V7_INDEX_HDR : 16)); }

static enum fs_result
read_extent(const struct ourfs_v7_volume *v, const struct extent_ref *ref, unsigned char sector[OURFS_V7_SECTOR])
{
    if (ref->block < v->data || ref->block >= v->blocks) { return FS_CORRUPT; }
    if (read_block(v, ref->block, sector) != FS_OK) { return FS_IO; }
    unsigned char digest[32];
    hash_sector(sector, digest);
    return same(digest, ref->digest, sizeof(digest)) ? FS_OK : FS_CORRUPT;
}

static struct extent_ref index_child(const unsigned char *row)
{
    struct extent_ref ref = {.block = get64(row + 8), .first = get64(row)};
    memcpy(ref.digest, row + 16, sizeof(ref.digest));
    return ref;
}

/* As validation associates every shared block with a stable coordinate,
 * there is at most one path to inspect per file and candidate. */
static enum fs_result tree_references(
    const struct ourfs_v7_volume *v, uint64_t root, uint64_t blocks, uint64_t logical, unsigned tag, uint64_t physical,
    bool *found)
{
    unsigned char sector[OURFS_V7_SECTOR];
    if (root < v->data || root >= v->blocks) { return FS_CORRUPT; }
    if (read_block(v, root, sector) != FS_OK) { return FS_IO; }
    while (same(sector, idx_magic, sizeof(idx_magic))) {
        unsigned level, count;
        enum fs_result r = parse_index_header(v, sector, 0, blocks, false, 0, false, &level, &count);
        if (r != FS_OK) { return r; }
        uint64_t first = extent_first(sector, level);
        if (logical < first || (tag != V7_DATA_TAG && tag > level + 1)) { return FS_OK; }
        if (tag == level + 1) {
            if (physical == root && logical == first) { *found = true; }
            return FS_OK;
        }
        const unsigned char *row = sector + V7_INDEX_HDR;
        for (unsigned i = 1; i < count && get64(row + V7_INDEX_ROW) <= logical; ++i) { row += V7_INDEX_ROW; }
        struct extent_ref child = index_child(row);
        r = read_extent(v, &child, sector);
        if (r != FS_OK) { return r; }
        root = child.block;
        if (level > 1 && (!same(sector, idx_magic, sizeof(idx_magic)) || get64(sector + 8) != level - 1)) {
            return FS_CORRUPT;
        }
        if (level == 1 && same(sector, idx_magic, sizeof(idx_magic))) { return FS_CORRUPT; }
    }
    if (tag != 1 && tag != V7_DATA_TAG) { return FS_OK; }
    for (uint64_t visited = 0; visited < v->blocks; ++visited) {
        uint64_t rows = get64(sector + 8);
        if (!rows || rows > OURFS_V7_LEAF_ROWS) { return FS_CORRUPT; }
        uint64_t first = extent_first(sector, 0);
        if (logical < first) { return FS_OK; }
        if (tag == 1 && physical == root && logical == first) {
            *found = true;
            return FS_OK;
        }
        if (tag == V7_DATA_TAG) {
            for (unsigned i = 0; i < rows; ++i) {
                const unsigned char *row = sector + 16 + i * V7_CHECKED_ROW;
                if (get64(row) == logical && get64(row + 8) == physical) {
                    *found = true;
                    return FS_OK;
                }
            }
        }
        root = get64(sector);
        if (!root) { return FS_OK; }
        if (root < v->data || root >= v->blocks) { return FS_CORRUPT; }
        if (read_block(v, root, sector) != FS_OK) { return FS_IO; }
    }
    return FS_CORRUPT;
}

static enum fs_result extent_referenced(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned owner, uint64_t block, uint64_t first,
    unsigned tag, bool *shared)
{
    *shared = false;
    if (work->peer_owner == owner) {
        for (unsigned i = 0; i < work->peer_count; ++i) {
            uint64_t root = work->peers[i].root, blocks = work->peers[i].blocks;
            if (!tag && root == block) {
                *shared = true;
                return FS_OK;
            }
            if (!tag || first >= blocks) { continue; }
            enum fs_result r = tree_references(v, root, blocks, first, tag, block, shared);
            if (r != FS_OK || *shared) { return r; }
        }
        return FS_OK;
    }
    unsigned total = total_inodes_mut(v, work);
    unsigned peers = 0;
    unsigned char inode[OURFS_V7_SECTOR];
    for (unsigned id = 2; id <= total; ++id) {
        if (id == owner) { continue; }
        enum fs_result r = inode_at_mut(v, work, id, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode), root = get64(inode + 24), size = get64(inode + 16);
        if ((kind != V7_REGULAR && kind != V7_STAGED_REGULAR) || !root) { continue; }
        uint64_t blocks = size ? (size - 1) / V7_BLOCK_BYTES + 1 : 0;
        if (peers < sizeof(work->peers) / sizeof(*work->peers)) {
            work->peers[peers].root = root;
            work->peers[peers].blocks = blocks;
        }
        ++peers;
        if (!tag) {
            if (root == block) {
                *shared = true;
                return FS_OK;
            }
            continue;
        }
        if (first >= blocks) { continue; }
        r = tree_references(v, root, blocks, first, tag, block, shared);
        if (r != FS_OK || *shared) { return r; }
    }
    if (peers <= sizeof(work->peers) / sizeof(*work->peers)) {
        work->peer_owner = owner;
        work->peer_count = peers;
    }
    return FS_OK;
}

static enum fs_result retire_extent(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned owner, uint64_t block, uint64_t first,
    unsigned tag)
{
    if (v->features & OURFS_V7_PATH_COW) {
        bool shared;
        enum fs_result r = extent_referenced(v, work, owner, block, first, tag, &shared);
        if (r != FS_OK || shared) { return r; }
    }
    return free_block(v, work, block);
}

static enum fs_result release_leaf_chain(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, uint64_t leaf, bool in_tree, unsigned owner)
{
    unsigned char sector[OURFS_V7_SECTOR];
    uint64_t logical = 0;
    while (leaf) {
        if (leaf < v->data || leaf >= v->blocks) { return FS_CORRUPT; }
        if (read_block(v, leaf, sector) != FS_OK) { return FS_IO; }
        if (same(sector, idx_magic, sizeof(idx_magic))) { return FS_CORRUPT; }
        if (in_tree && get64(sector) != 0) { return FS_CORRUPT; }
        uint64_t entries = get64(sector + 8);
        if (!entries || entries > OURFS_V7_LEAF_ROWS) { return FS_CORRUPT; }
        for (unsigned i = 0; i < entries; ++i) {
            const unsigned char *row = sector + 16 + i * V7_CHECKED_ROW;
            uint64_t first = get64(row);
            if (first < logical || first == UINT64_MAX || get64(row + 16) != 1) { return FS_CORRUPT; }
            logical = first + 1;
            enum fs_result r = retire_extent(v, work, owner, get64(row + 8), first, V7_DATA_TAG);
            if (r != FS_OK) { return r; }
        }
        enum fs_result r = retire_extent(v, work, owner, leaf, extent_first(sector, 0), 1);
        if (r != FS_OK) { return r; }
        leaf = get64(sector);
    }
    return FS_OK;
}

static enum fs_result release_index_node(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, uint64_t node_blk, uint64_t expected_level,
    bool check_level, unsigned owner)
{
    uint64_t children[OURFS_V7_INDEX_ROWS];
    unsigned level = 0, count = 0;
    uint64_t first;
    {
        unsigned char sector[OURFS_V7_SECTOR];
        if (node_blk < v->data || node_blk >= v->blocks) { return FS_CORRUPT; }
        if (read_block(v, node_blk, sector) != FS_OK) { return FS_IO; }
        enum fs_result r =
            parse_index_header(v, sector, 0, UINT64_MAX, false, expected_level, check_level, &level, &count);
        if (r != FS_OK) { return r; }
        for (unsigned i = 0; i < count; ++i) { children[i] = get64(sector + V7_INDEX_HDR + i * V7_INDEX_ROW + 8); }
        first = extent_first(sector, level);
    }
    for (unsigned i = 0; i < count; ++i) {
        enum fs_result r = level == 1 ? release_leaf_chain(v, work, children[i], true, owner)
                                      : release_index_node(v, work, children[i], level - 1, true, owner);
        if (r != FS_OK) { return r; }
    }
    return retire_extent(v, work, owner, node_blk, first, level + 1);
}

static enum fs_result
release_file(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned owner, uint64_t root_blk)
{
    if (!root_blk) { return FS_OK; }
    if (root_blk < v->data || root_blk >= v->blocks) { return FS_CORRUPT; }
    unsigned char sector[OURFS_V7_SECTOR];
    bool shared;
    enum fs_result r = extent_referenced(v, work, owner, root_blk, 0, 0, &shared);
    if (r != FS_OK || shared) { return r; }
    if (read_block(v, root_blk, sector) != FS_OK) { return FS_IO; }
    return same(sector, idx_magic, sizeof(idx_magic)) ? release_index_node(v, work, root_blk, 0, false, owner)
                                                      : release_leaf_chain(v, work, root_blk, false, owner);
}

static enum fs_result
parent_and_name(const struct ourfs_v7_volume *v, const char *path, unsigned *parent, unsigned char name[64])
{
    if (!path || *path != '/') { return FS_BAD_ARGUMENT; }
    char directory[RAMFS_PATH_MAX];
    size_t end = 0, last = 0;
    while (path[end] && end < sizeof(directory) - 1) {
        if (path[end] == '/') { last = end; }
        ++end;
    }
    if (path[end]) { return FS_PATH_TOO_LONG; }
    if (end <= last + 1 || end - last - 1 >= 64) { return FS_BAD_ARGUMENT; }
    size_t length = end - last - 1;
    memset(name, 0, 64);
    memcpy(name, path + last + 1, length);
    if (!entry_name(name)) { return FS_BAD_ARGUMENT; }
    size_t bytes = last ? last : 1;
    memcpy(directory, path, bytes);
    directory[bytes] = 0;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, directory, parent, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_DIRECTORY) { return FS_NOT_DIR; }
    return allows(v, inode, 0300) ? FS_OK : FS_ACCESS;
}

static enum fs_result new_inode(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, unsigned kind, unsigned *id,
    unsigned char *inode)
{
    unsigned parent;
    unsigned char name[64];
    enum fs_result r = parent_and_name(v, path, &parent, name);
    if (r != FS_OK) { return r; }
    r = alloc_inode_mut(v, work, id);
    if (r != FS_OK) { return r; }
    memset(inode, 0, OURFS_V7_SECTOR);
    put64(inode, kind);
    put64(inode + 8, parent);
    memcpy(inode + 32, name, sizeof(name));
    if ((v->features & OURFS_V7_COMPRESSED) && parent != 1) {
        unsigned char ancestor[OURFS_V7_SECTOR];
        r = inode_at_mut(v, work, parent, ancestor);
        if (r != FS_OK) { return r; }
        put64(inode + INODE_COMPRESSION_OFF, get64(ancestor + INODE_COMPRESSION_OFF));
    }
    if (v->features & OURFS_V7_OWNERS) {
        unsigned mode = kind == V7_DIRECTORY ? 0777 : 0666;
        put64(inode + INODE_MODE, MODE_PRESENT | (mode & ~v->umask));
        put64(inode + INODE_UID, v->uid);
        put64(inode + INODE_GID, v->gid);
    }
    return FS_OK;
}

/* Charge each reachable name independently. Holes are charged at logical
 * length, so a reflink or a rename cannot bypass a destination quota. */
static enum fs_result subtree_usage(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned root, uint64_t *nodes, uint64_t *blocks)
{
    unsigned total = total_inodes_mut(v, work);
    *nodes = 0;
    *blocks = 0;
    if (!total || root > total) { return FS_CORRUPT; }
    for (unsigned id = 2; id <= total; ++id) {
        if (id == root) { continue; }
        unsigned char inode[512];
        enum fs_result r = inode_at_mut(v, work, id, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode), parent = get64(inode + 8), size = get64(inode + 16);
        if (kind != V7_REGULAR && kind != V7_DIRECTORY) { continue; }
        for (unsigned depth = 0; parent; ++depth) {
            if (parent > total || depth >= total) { return FS_CORRUPT; }
            if (parent == root) {
                ++*nodes;
                if (kind == V7_REGULAR) { *blocks += size / V7_BLOCK_BYTES + (size % V7_BLOCK_BYTES != 0); }
                break;
            }
            if (parent == 1) { break; }
            r = inode_at_mut(v, work, (unsigned)parent, inode);
            if (r != FS_OK) { return r; }
            parent = get64(inode + 8);
        }
    }
    return FS_OK;
}

static enum fs_result check_quotas(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    unsigned char inode[512];
    enum fs_result r;
    if (work) {
        const unsigned char *root = staged(work, block_lba(v, v->inodes));
        if (!(root ? get64(root + ROOT_QUOTAS) != 0 : work->quotas_enabled)) { return FS_OK; }
    } else {
        r = inode_at(v, 1, inode);
        if (r != FS_OK || !get64(inode + ROOT_QUOTAS)) { return r; }
    }
    unsigned total = total_inodes_mut(v, work);
    for (unsigned id = 2; id <= total; ++id) {
        r = inode_at_mut(v, work, id, inode);
        if (r != FS_OK) { return r; }
        if (get64(inode) != V7_DIRECTORY) { continue; }
        uint64_t max_nodes = get64(inode + INODE_QUOTA_NODES), max_blocks = get64(inode + INODE_QUOTA_BLOCKS);
        if (!max_nodes && !max_blocks) { continue; }
        uint64_t nodes, blocks;
        r = subtree_usage(v, work, id, &nodes, &blocks);
        if (r != FS_OK) { return r; }
        if ((max_nodes && nodes > max_nodes) || (max_blocks && blocks > max_blocks)) { return FS_NO_SPACE; }
    }
    return FS_OK;
}

static enum fs_result commit_mutation(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    enum fs_result r = check_quotas(v, work);
    return r == FS_OK ? ourfs_v7_commit(&v->journal, work->edits, work->count) : r;
}

enum fs_result ourfs_v7_quota(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, struct ourfs_v7_quota *info,
    bool change)
{
    unsigned char inode[512], root[512];
    unsigned id;
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (id == 1 || get64(inode) != V7_DIRECTORY) { return FS_BAD_ARGUMENT; }
    if (!change) {
        info->max_nodes = get64(inode + INODE_QUOTA_NODES);
        info->max_blocks = get64(inode + INODE_QUOTA_BLOCKS);
        return subtree_usage(v, NULL, id, &info->nodes, &info->blocks);
    }
    if (v->uid) { return FS_ACCESS; }
    r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    r = inode_at(v, 1, root);
    if (r != FS_OK) { return r; }
    put64(root + ROOT_QUOTAS, 1);
    r = stage(work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    put64(inode + INODE_QUOTA_NODES, info->max_nodes);
    put64(inode + INODE_QUOTA_BLOCKS, info->max_blocks);
    uint64_t lba;
    r = inode_lba_mut(v, work, id, &lba);
    if (r == FS_OK) { r = stage(work, lba, inode); }
    return r == FS_OK ? commit_mutation(v, work) : r;
}

static enum fs_result
publish_inode(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned id, unsigned char *inode)
{
    uint64_t lba = 0;
    enum fs_result r = inode_lba_mut(v, work, id, &lba);
    if (r != FS_OK) { return r; }
    if ((v->features & OURFS_V7_LARGE_INDEX) && id != 1) {
        unsigned char prior[OURFS_V7_SECTOR];
        r = read_sector_staged(v, work, lba, prior);
        if (r != FS_OK) { return r; }
        if (!get64(prior)) {
            r = index_change(v, work, id, inode, true);
            if (r != FS_OK) { return r; }
        }
    }
    r = stage(work, lba, inode);
    return r == FS_OK ? commit_mutation(v, work) : r;
}

#include "ourfs_v7_extent_update.inc"

enum fs_result ourfs_v7_replace(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, uint64_t size, uint64_t offset,
    const void *payload, size_t bytes, bool preserve)
{
    if (size > ourfs_v7_write_limit(v)) { return FS_FILE_TOO_LARGE; }
    if (offset > size || bytes > size - offset || (bytes && !payload)) { return FS_BAD_ARGUMENT; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &id, inode);
    bool creating = r == FS_NOT_FOUND && !preserve;
    if (creating) { r = new_inode(v, work, path, V7_REGULAR, &id, inode); }
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_REGULAR) { return FS_IS_DIR; }
    if (!creating && !allows(v, inode, 0200)) { return FS_ACCESS; }

    return replace_inode_data(v, work, id, inode, size, offset, payload, bytes, preserve);
}

enum fs_result ourfs_v7_patch_inode(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned id, uint64_t size, uint64_t offset,
    const void *data, size_t length)
{
    if (size > ourfs_v7_write_limit(v)) { return FS_FILE_TOO_LARGE; }
    if (offset > size || length > size - offset || (length && !data)) { return FS_BAD_ARGUMENT; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned char inode[OURFS_V7_SECTOR];
    r = inode_at(v, id, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_REGULAR && get64(inode) != V7_STAGED_REGULAR) { return FS_BAD_HANDLE; }
    return replace_inode_data(v, work, id, inode, size, offset, data, length, true);
}

enum fs_result ourfs_v7_mkdir(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &id, inode);
    if (r != FS_NOT_FOUND) { return r == FS_OK ? FS_EXISTS : r; }
    r = new_inode(v, work, path, V7_DIRECTORY, &id, inode);
    return r == FS_OK ? publish_inode(v, work, id, inode) : r;
}

enum fs_result
ourfs_v7_chmod(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, unsigned mode)
{
    if (!(v->features & OURFS_V7_OWNERS)) { return FS_UNSUPPORTED; }
    if (mode > 0777) { return FS_BAD_ARGUMENT; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (v->uid && v->uid != get64(inode + INODE_UID)) { return FS_ACCESS; }
    put64(inode + INODE_MODE, MODE_PRESENT | mode);
    return publish_inode(v, work, id, inode);
}

enum fs_result ourfs_v7_chown(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, unsigned uid, unsigned gid)
{
    if (!(v->features & OURFS_V7_OWNERS)) { return FS_UNSUPPORTED; }
    if (v->uid) { return FS_ACCESS; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    put64(inode + INODE_MODE, MODE_PRESENT | inode_mode(inode));
    put64(inode + INODE_UID, uid);
    put64(inode + INODE_GID, gid);
    return publish_inode(v, work, id, inode);
}

enum fs_result ourfs_v7_compression(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, bool *enabled, bool set)
{
    if (!enabled || (set && !work)) { return FS_BAD_ARGUMENT; }
    if (!(v->features & OURFS_V7_COMPRESSED)) { return FS_UNSUPPORTED; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (id == 1 && set) { return FS_UNSUPPORTED; }
    if (!set) {
        *enabled = id == 1 || !get64(inode + INODE_COMPRESSION_OFF);
        return FS_OK;
    }
    if (v->uid && v->uid != get64(inode + INODE_UID)) { return FS_ACCESS; }
    if (get64(inode + INODE_SNAPSHOT)) { return FS_READ_ONLY; }
    r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    put64(inode + INODE_COMPRESSION_OFF, !*enabled);
    return publish_inode(v, work, id, inode);
}

static enum fs_result may_remove(const struct ourfs_v7_volume *v, const unsigned char *inode)
{
    if (!v->uid) { return FS_OK; }
    unsigned char parent[OURFS_V7_SECTOR];
    enum fs_result r = inode_at(v, (unsigned)get64(inode + 8), parent);
    if (r != FS_OK) { return r; }
    return allows(v, parent, 0300) ? FS_OK : FS_ACCESS;
}

static enum fs_result
stage_orphan(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned id, unsigned char *inode)
{
    uint64_t lba;
    enum fs_result r = inode_lba_mut(v, work, id, &lba);
    if (r != FS_OK) { return r; }
    put64(inode, V7_STAGED_REGULAR);
    put64(inode + 8, 0);
    memset(inode + 32, 0, 64);
    return stage(work, lba, inode);
}

enum fs_result ourfs_v7_stage_file(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, bool append, unsigned *id,
    uint64_t *size)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned prior;
    unsigned char old[OURFS_V7_SECTOR], inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &prior, old);
    bool exists = r == FS_OK;
    if (exists) {
        if (!append) { return FS_EXISTS; }
        if (get64(old) != V7_REGULAR) { return FS_IS_DIR; }
        if (!allows(v, old, 0600)) { return FS_ACCESS; }
    } else if (r != FS_NOT_FOUND) {
        return r;
    }
    unsigned slot;
    r = new_inode(v, work, path, V7_REGULAR, &slot, inode);
    if (r != FS_OK) { return r; }
    if (exists && (v->features & OURFS_V7_COMPRESSED)) {
        put64(inode + INODE_COMPRESSION_OFF, get64(old + INODE_COMPRESSION_OFF));
    }
    if (exists && (v->features & OURFS_V7_PATH_COW) && get64(old + INODE_RADIX) == 1) {
        put64(inode + 16, get64(old + 16));
        put64(inode + 24, get64(old + 24));
        put64(inode + INODE_RADIX, get64(old + INODE_RADIX));
    }
    r = stage_orphan(v, work, slot, inode);
    if (r == FS_OK) { r = commit_mutation(v, work); }
    if (r == FS_OK) {
        *id = slot;
        *size = get64(inode + 16);
    }
    return r;
}

enum fs_result ourfs_v7_publish_file(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, unsigned id, bool replace)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned char inode[OURFS_V7_SECTOR], other[OURFS_V7_SECTOR], name[64];
    r = inode_at(v, id, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_STAGED_REGULAR || get64(inode + 8) || inode[32]) { return FS_BAD_HANDLE; }
    unsigned parent, target;
    r = parent_and_name(v, path, &parent, name);
    if (r != FS_OK) { return r; }
    r = lookup(v, path, &target, other);
    if (r == FS_OK) {
        if (!replace) { return FS_EXISTS; }
        if (get64(other) != V7_REGULAR) { return FS_IS_DIR; }
        if (!allows(v, other, 0200)) { return FS_ACCESS; }
        /* Swap only the file payload. Preserve the named inode's metadata. */
        const unsigned fields[] = {16, 24, INODE_RADIX};
        for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
            unsigned at = fields[i];
            uint64_t old = get64(other + at);
            put64(other + at, get64(inode + at));
            put64(inode + at, old);
        }
        uint64_t lba;
        r = inode_lba_mut(v, work, target, &lba);
        if (r == FS_OK) { r = stage(work, lba, other); }
    } else if (r == FS_NOT_FOUND) {
        put64(inode, V7_REGULAR);
        put64(inode + 8, parent);
        memcpy(inode + 32, name, sizeof(name));
        r = index_change(v, work, id, inode, true);
    }
    uint64_t lba;
    if (r == FS_OK) { r = inode_lba_mut(v, work, id, &lba); }
    if (r == FS_OK) { r = stage(work, lba, inode); }
    return r == FS_OK ? commit_mutation(v, work) : r;
}

enum fs_result ourfs_v7_unlink_open(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, bool directory, bool keep)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (id == 1) { return FS_BUSY; }
    r = may_remove(v, inode);
    if (r != FS_OK) { return r; }
    if (directory != (get64(inode) == V7_DIRECTORY)) { return directory ? FS_NOT_DIR : FS_IS_DIR; }
    r = index_change(v, work, id, inode, false);
    if (r != FS_OK) { return r; }
    if (keep && !directory) {
        r = stage_orphan(v, work, id, inode);
        return r == FS_OK ? commit_mutation(v, work) : r;
    }
    unsigned total = total_inodes_mut(v, work);
    if (directory) {
        for (unsigned i = 2; i <= total; ++i) {
            r = inode_at_mut(v, work, i, inode);
            if (r != FS_OK) { return r; }
            if (get64(inode) && get64(inode + 8) == id) { return FS_NOT_EMPTY; }
        }
    } else {
        r = release_file(v, work, id, get64(inode + 24));
        if (r != FS_OK) { return r; }
    }
    uint64_t lba = 0;
    r = inode_lba_mut(v, work, id, &lba);
    if (r != FS_OK) { return r; }
    r = stage(work, lba, empty);
    if (r != FS_OK) { return r; }
    r = shrink_inode_table(v, work);
    return r == FS_OK ? commit_mutation(v, work) : r;
}

enum fs_result
ourfs_v7_unlink(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path, bool directory)
{ return ourfs_v7_unlink_open(v, work, path, directory, false); }

enum fs_result ourfs_v7_rename_open(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *from, const char *to, bool replace,
    bool keep)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id, target = 0, parent;
    unsigned char inode[OURFS_V7_SECTOR], other[OURFS_V7_SECTOR], name[64];
    r = lookup(v, from, &id, inode);
    if (r != FS_OK) { return r; }
    if (id == 1) { return FS_BUSY; }
    r = may_remove(v, inode);
    if (r != FS_OK) { return r; }
    r = parent_and_name(v, to, &parent, name);
    if (r != FS_OK) { return r; }
    r = lookup(v, to, &target, other);
    bool replacing = false;
    if (r == FS_OK) {
        if (target == id) { return FS_OK; }
        if (!replace) { return FS_EXISTS; }
        if (get64(other) == V7_DIRECTORY || get64(inode) == V7_DIRECTORY) { return FS_UNSUPPORTED; }
        r = index_change(v, work, target, other, false);
        if (r != FS_OK) { return r; }
        if (keep) {
            r = stage_orphan(v, work, target, other);
        } else {
            r = release_file(v, work, target, get64(other + 24));
            uint64_t target_lba = 0;
            if (r == FS_OK) { r = inode_lba_mut(v, work, target, &target_lba); }
            if (r == FS_OK) { r = stage(work, target_lba, empty); }
        }
        if (r != FS_OK) { return r; }
        replacing = true;
    } else if (r != FS_NOT_FOUND) {
        return r;
    }
    unsigned total = total_inodes_mut(v, work);
    for (unsigned ancestor = parent, depth = 0; ancestor != 1; ++depth) {
        if (ancestor == id) { return FS_BAD_ARGUMENT; }
        if (!ancestor || ancestor > total || depth >= total) { return FS_CORRUPT; }
        r = inode_at_mut(v, work, ancestor, other);
        if (r != FS_OK) { return r; }
        if (get64(other) != V7_DIRECTORY) { return FS_CORRUPT; }
        ancestor = (unsigned)get64(other + 8);
    }
    r = inode_at_mut(v, work, id, inode);
    if (r != FS_OK) { return r; }
    r = index_change(v, work, id, inode, false);
    if (r != FS_OK) { return r; }
    put64(inode + 8, parent);
    memcpy(inode + 32, name, sizeof(name));
    r = index_change(v, work, id, inode, true);
    if (r != FS_OK) { return r; }
    uint64_t lba = 0;
    r = inode_lba_mut(v, work, id, &lba);
    if (r != FS_OK) { return r; }
    r = stage(work, lba, inode);
    if (r != FS_OK) { return r; }
    if (replacing) {
        r = shrink_inode_table(v, work);
        if (r != FS_OK) { return r; }
    }
    return commit_mutation(v, work);
}

enum fs_result ourfs_v7_rename(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *from, const char *to, bool replace)
{ return ourfs_v7_rename_open(v, work, from, to, replace, false); }

enum fs_result
ourfs_v7_reflink(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *from, const char *to)
{
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r = lookup(v, from, &id, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_REGULAR) { return FS_IS_DIR; }
    if (!allows(v, inode, 0400)) { return FS_ACCESS; }
    uint64_t size = get64(inode + 16), leaf = get64(inode + 24), radix = get64(inode + INODE_RADIX);
    r = lookup(v, to, &id, inode);
    if (r != FS_NOT_FOUND) { return r == FS_OK ? FS_EXISTS : r; }
    r = new_inode(v, work, to, V7_REGULAR, &id, inode);
    if (r != FS_OK) { return r; }
    put64(inode + 16, size);
    put64(inode + 24, leaf);
    put64(inode + INODE_RADIX, radix);
    return publish_inode(v, work, id, inode);
}

static enum fs_result flush_work(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    if (!work->count) { return FS_OK; }
    enum fs_result r = commit_mutation(v, work);
    work->count = 0;
    work->peer_owner = 0;
    return r;
}

static enum fs_result
trim_detached_file(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned id, unsigned char *inode)
{
    uint64_t root = get64(inode + 24), size = get64(inode + 16);
    if (!(v->features & OURFS_V7_PATH_COW) || get64(inode + INODE_RADIX) != 1 || root < v->data || root >= v->blocks) {
        return FS_NO_SPACE;
    }
    unsigned char node[OURFS_V7_SECTOR];
    enum fs_result r = read_block(v, root, node);
    if (r != FS_OK) { return r; }
    for (unsigned depth = 0; same(node, idx_magic, sizeof(idx_magic)); ++depth) {
        if (depth >= tree_max_level(v)) { return FS_CORRUPT; }
        unsigned level, count;
        r = parse_index_header(v, node, 0, (size - 1) / V7_BLOCK_BYTES + 1, false, 0, false, &level, &count);
        if (r != FS_OK) { return r; }
        struct extent_ref child = index_child(node + V7_INDEX_HDR + (count - 1) * V7_INDEX_ROW);
        r = read_extent(v, &child, node);
        if (r != FS_OK) { return r; }
    }
    if (get64(node) || !get64(node + 8) || get64(node + 8) > OURFS_V7_LEAF_ROWS) { return FS_CORRUPT; }
    uint64_t first = extent_first(node, 0);
    if (!size || first > (size - 1) / V7_BLOCK_BYTES) { return FS_CORRUPT; }
    work->count = 0;
    work->peer_owner = 0;
    work->released = false;
    work->allocation_next = v->data;
    return replace_inode_data(v, work, id, inode, first * V7_BLOCK_BYTES, 0, NULL, 0, true);
}

static bool orphan_inode(const unsigned char *inode)
{ return get64(inode) == V7_STAGED_REGULAR && !get64(inode + 8) && same(inode + 32, empty, 64); }

enum fs_result ourfs_v7_reap(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned id)
{
    unsigned char inode[OURFS_V7_SECTOR];
    for (;;) {
        enum fs_result r = inode_at(v, id, inode);
        if (r != FS_OK || !orphan_inode(inode)) { return r; }
        r = mutation_begin(v, work);
        if (r != FS_OK) { return r; }
        r = release_file(v, work, id, get64(inode + 24));
        if (r == FS_NO_SPACE) {
            r = trim_detached_file(v, work, id, inode);
            if (r == FS_OK) { continue; }
        }
        uint64_t lba;
        if (r == FS_OK) { r = inode_lba_mut(v, work, id, &lba); }
        if (r == FS_OK) { r = stage(work, lba, empty); }
        if (r == FS_OK) { r = shrink_inode_table(v, work); }
        return r == FS_OK ? flush_work(v, work) : r;
    }
}

enum fs_result ourfs_v7_reap_all(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    if (!(v->features & OURFS_V7_CHECKED) || !v->device->write || !v->device->flush) { return FS_OK; }
    for (unsigned id = ourfs_v7_total_inodes(v); id > 1; --id) {
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r = inode_at(v, id, inode);
        if (r != FS_OK) { return r; }
        if (!orphan_inode(inode)) { continue; }
        r = ourfs_v7_reap(v, work, id);
        if (r != FS_OK) { return r; }
        unsigned total = ourfs_v7_total_inodes(v);
        if (id > total) { id = total + 1; }
    }
    return FS_OK;
}

/* The detached root is a durable deletion cursor. Each committed step drops
 * a leaf and only the blocks that no remaining inode references. */
enum fs_result
ourfs_v7_reclaim(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned budget, unsigned *steps)
{
    if (!v || !work || !steps) { return FS_BAD_ARGUMENT; }
    *steps = 0;
    if (!(v->features & OURFS_V7_LARGE_INDEX)) { return FS_OK; }
    unsigned char root[OURFS_V7_SECTOR], inode[OURFS_V7_SECTOR];
    uint64_t root_lba = block_lba(v, v->inodes);
    if (read_block(v, v->inodes, root) != FS_OK) { return FS_IO; }
    uint64_t removing = get64(root + ROOT_DELETE), staging = get64(root + ROOT_STAGE_ROOT);
    work->quotas_enabled = get64(root + ROOT_QUOTAS) != 0;
    if (!removing && !staging) { return FS_OK; }
    if (!v->device->write || !v->device->flush) { return FS_READ_ONLY; }
    if ((removing && staging) || (removing ? removing : staging) <= 1 ||
        (removing ? removing : staging) > ourfs_v7_total_inodes(v)) {
        return FS_CORRUPT;
    }
    unsigned detached = (unsigned)(removing ? removing : staging);
    enum fs_result r = inode_at(v, detached, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_STAGED_DIRECTORY || get64(inode + 8)) { return FS_CORRUPT; }
    for (; *steps < budget;) {
        ++*steps;
        unsigned total = ourfs_v7_total_inodes(v), leaf = detached;
        for (unsigned depth = 0;; ++depth) {
            if (depth >= total) { return FS_CORRUPT; }
            unsigned child = total;
            for (; child > 1; --child) {
                r = inode_at(v, child, inode);
                if (r != FS_OK) { return r; }
                if (get64(inode) && get64(inode + 8) == leaf) { break; }
            }
            if (child == 1) { break; }
            leaf = child;
        }
        r = inode_at(v, leaf, inode);
        if (r != FS_OK) { return r; }
        work->count = 0;
        work->peer_owner = 0;
        work->released = false;
        uint64_t kind = get64(inode);
        if (kind == V7_REGULAR || kind == V7_DIRECTORY) {
            r = index_change(v, work, leaf, inode, false);
            if (r != FS_OK) { return r; }
        }
        if (kind == V7_REGULAR || kind == V7_STAGED_REGULAR) {
            r = release_file(v, work, leaf, get64(inode + 24));
            if (r == FS_NO_SPACE) {
                r = trim_detached_file(v, work, leaf, inode);
                if (r == FS_OK) { continue; }
            }
            if (r != FS_OK) { return r; }
        } else if (kind != V7_DIRECTORY && kind != V7_STAGED_DIRECTORY) {
            return FS_CORRUPT;
        }
        uint64_t lba;
        r = inode_lba_mut(v, work, leaf, &lba);
        if (r == FS_OK) { r = stage(work, lba, empty); }
        if (r == FS_OK) { r = shrink_inode_table(v, work); }
        if (r != FS_OK) { return r; }
        if (leaf == detached) {
            r = read_sector_staged(v, work, root_lba, root);
            if (r != FS_OK) { return r; }
            put64(root + ROOT_DELETE, 0);
            memset(root + ROOT_STAGE_ROOT, 0, 32);
            r = stage(work, root_lba, root);
            if (r != FS_OK) { return r; }
            return flush_work(v, work);
        }
        r = flush_work(v, work);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

enum fs_result ourfs_v7_resume(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    unsigned steps;
    return ourfs_v7_reclaim(v, work, UINT32_MAX, &steps);
}

enum fs_result
ourfs_v7_snapshot_detach(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path)
{
    if (!v || v->uid) { return FS_ACCESS; }
    if (!(v->features & OURFS_V7_LARGE_INDEX)) { return FS_UNSUPPORTED; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR], root[OURFS_V7_SECTOR];
    r = inode_at(v, 1, root);
    if (r != FS_OK) { return r; }
    if (get64(root + ROOT_DELETE)) { return FS_BUSY; }
    r = lookup(v, path, &id, inode);
    if (r != FS_OK) { return r; }
    if (id == 1 || get64(inode) != V7_DIRECTORY || get64(inode + INODE_SNAPSHOT) != 1) { return FS_ACCESS; }
    r = index_change(v, work, id, inode, false);
    if (r != FS_OK) { return r; }
    put64(inode, V7_STAGED_DIRECTORY);
    put64(inode + 8, 0);
    put64(inode + INODE_NAME_NEXT, 0);
    uint64_t lba, root_lba = block_lba(v, v->inodes);
    r = inode_lba_mut(v, work, id, &lba);
    if (r == FS_OK) { r = stage(work, lba, inode); }
    if (r == FS_OK) { r = read_sector_staged(v, work, root_lba, root); }
    if (r != FS_OK) { return r; }
    put64(root + ROOT_DELETE, id);
    r = stage(work, root_lba, root);
    if (r == FS_OK) { r = flush_work(v, work); }
    return r;
}

enum fs_result
ourfs_v7_snapshot_remove(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *path)
{
    enum fs_result r = ourfs_v7_snapshot_detach(v, work, path);
    return r == FS_OK ? ourfs_v7_resume(v, work) : r;
}

static enum fs_result abort_staged_snapshot(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work)
{
    if (v->features & OURFS_V7_LARGE_INDEX) { return ourfs_v7_resume(v, work); }
    work->count = 0;
    unsigned total = total_inodes_mut(v, work);
    unsigned char inode[OURFS_V7_SECTOR];
    for (unsigned n = 2; n <= total; ++n) {
        enum fs_result r = inode_at_mut(v, work, n, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode);
        if (kind != V7_STAGED_REGULAR && kind != V7_STAGED_DIRECTORY) { continue; }
        uint64_t lba = 0;
        r = inode_lba_mut(v, work, n, &lba);
        if (r != FS_OK) { return r; }
        r = stage(work, lba, empty);
        if (r != FS_OK) { return r; }
        if (work->count >= OURFS_V7_MUTATION_EDITS - 4) {
            r = flush_work(v, work);
            if (r != FS_OK) { return r; }
        }
    }
    enum fs_result r = flush_work(v, work);
    if (r != FS_OK) { return r; }
    for (;;) {
        unsigned before = total_inodes_mut(v, work);
        r = shrink_inode_table(v, work);
        if (r != FS_OK) { return r; }
        unsigned after = total_inodes_mut(v, work);
        if (after == before) { break; }
        r = flush_work(v, work);
        if (r != FS_OK) { return r; }
    }
    if (work->count >= OURFS_V7_MUTATION_EDITS) {
        r = flush_work(v, work);
        if (r != FS_OK) { return r; }
    }
    unsigned char root[OURFS_V7_SECTOR];
    r = read_sector_staged(v, work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    memset(root + ROOT_STAGE_ROOT, 0, 32);
    r = stage(work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    return flush_work(v, work);
}

static void init_staged_inode(
    unsigned char *dst, const unsigned char *src, unsigned kind, unsigned parent, unsigned orig_id,
    const unsigned char *name_override)
{
    memcpy(dst, src, OURFS_V7_SECTOR);
    memset(dst + INODE_STAGE_ORIGIN, 0, INODE_RADIX - INODE_STAGE_ORIGIN);
    memset(dst + INODE_QUOTA_NODES, 0, 16);
    put64(dst, kind);
    put64(dst + 8, parent);
    if (name_override) { memcpy(dst + 32, name_override, 64); }
    put64(dst + INODE_STAGE_ORIGIN, orig_id);
    if (kind == V7_STAGED_DIRECTORY) {
        put64(dst + INODE_STAGE_DONE, 0);
        put64(dst + INODE_STAGE_CURSOR, 2);
    }
}

static enum fs_result snapshot_staged(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned source, unsigned parent,
    const unsigned char name[64], unsigned initial_total)
{
    unsigned stage_root_id = 0;
    enum fs_result r = alloc_inode_mut(v, work, &stage_root_id);
    if (r != FS_OK) { return r; }
    unsigned char src_inode[OURFS_V7_SECTOR], cloned[OURFS_V7_SECTOR], root[OURFS_V7_SECTOR];
    r = inode_at_mut(v, work, source, src_inode);
    if (r != FS_OK) { return r; }
    /* Keep staging_root detached (parent=0) so scans and lookup cannot traverse it before final promotion. */
    init_staged_inode(cloned, src_inode, V7_STAGED_DIRECTORY, 0, source, name);
    uint64_t stage_lba = 0;
    r = inode_lba_mut(v, work, stage_root_id, &stage_lba);
    if (r != FS_OK) { return r; }
    r = stage(work, stage_lba, cloned);
    if (r != FS_OK) { return r; }

    r = read_sector_staged(v, work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    put64(root + ROOT_STAGE_ROOT, stage_root_id);
    put64(root + ROOT_STAGE_PARENT, parent);
    put64(root + ROOT_STAGE_SOURCE, source);
    put64(root + ROOT_STAGE_CURSOR, 0);
    r = stage(work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    r = flush_work(v, work);
    if (r != FS_OK) { return r; }

    for (;;) {
        unsigned cur_total = total_inodes_mut(v, work);
        unsigned d_id = 0;
        unsigned char d_inode[OURFS_V7_SECTOR];
        for (unsigned n = 2; n <= cur_total; ++n) {
            r = inode_at_mut(v, work, n, d_inode);
            if (r != FS_OK) { return r; }
            if (get64(d_inode) == V7_STAGED_DIRECTORY && !get64(d_inode + INODE_STAGE_DONE)) {
                d_id = n;
                break;
            }
        }
        if (!d_id) { break; }
        unsigned d_orig = (unsigned)get64(d_inode + INODE_STAGE_ORIGIN);
        unsigned c_start = (unsigned)get64(d_inode + INODE_STAGE_CURSOR);
        if (c_start < 2) { c_start = 2; }
        for (unsigned c_orig = c_start; c_orig <= initial_total; ++c_orig) {
            r = inode_at_mut(v, work, c_orig, src_inode);
            if (r != FS_OK) { return r; }
            uint64_t ckind = get64(src_inode);
            if ((ckind != V7_REGULAR && ckind != V7_DIRECTORY) || get64(src_inode + 8) != d_orig) { continue; }
            /* Reserve 6 edits: max 4 for inode expansion + 1 cloned child + 1 cursor flush. */
            if (work->count >= OURFS_V7_MUTATION_EDITS - 6) {
                put64(d_inode + INODE_STAGE_CURSOR, c_orig);
                uint64_t d_lba = 0;
                r = inode_lba_mut(v, work, d_id, &d_lba);
                if (r != FS_OK) { return r; }
                r = stage(work, d_lba, d_inode);
                if (r != FS_OK) { return r; }
                r = flush_work(v, work);
                if (r != FS_OK) { return r; }
            }
            unsigned c_staged = 0;
            r = alloc_inode_mut(v, work, &c_staged);
            if (r != FS_OK) {
                if (r == FS_NO_NODES || r == FS_NO_SPACE) {
                    enum fs_result abort_r = abort_staged_snapshot(v, work);
                    return abort_r == FS_OK ? r : abort_r;
                }
                return r;
            }
            init_staged_inode(
                cloned, src_inode, ckind == V7_DIRECTORY ? V7_STAGED_DIRECTORY : V7_STAGED_REGULAR, d_id, c_orig, NULL);
            uint64_t c_lba = 0;
            r = inode_lba_mut(v, work, c_staged, &c_lba);
            if (r != FS_OK) { return r; }
            r = stage(work, c_lba, cloned);
            if (r != FS_OK) { return r; }
        }
        put64(d_inode + INODE_STAGE_DONE, 1);
        put64(d_inode + INODE_STAGE_CURSOR, initial_total + 1);
        uint64_t d_lba = 0;
        r = inode_lba_mut(v, work, d_id, &d_lba);
        if (r != FS_OK) { return r; }
        r = stage(work, d_lba, d_inode);
        if (r != FS_OK) { return r; }
        if (work->count > OURFS_V7_MUTATION_EDITS - 6) {
            r = flush_work(v, work);
            if (r != FS_OK) { return r; }
        }
    }
    r = flush_work(v, work);
    if (r != FS_OK) { return r; }

    unsigned final_total = total_inodes_mut(v, work);
    for (unsigned n = 2; n <= final_total; ++n) {
        if (n == stage_root_id) { continue; }
        unsigned char inode[OURFS_V7_SECTOR];
        r = inode_at_mut(v, work, n, inode);
        if (r != FS_OK) { return r; }
        uint64_t kind = get64(inode);
        if (kind != V7_STAGED_REGULAR && kind != V7_STAGED_DIRECTORY) { continue; }
        put64(inode, kind == V7_STAGED_DIRECTORY ? V7_DIRECTORY : V7_REGULAR);
        memset(inode + INODE_STAGE_ORIGIN, 0, INODE_RADIX - INODE_STAGE_ORIGIN);
        r = index_change(v, work, n, inode, true);
        if (r != FS_OK) { return r; }
        uint64_t lba = 0;
        r = inode_lba_mut(v, work, n, &lba);
        if (r != FS_OK) { return r; }
        r = stage(work, lba, inode);
        if (r != FS_OK) { return r; }
        if (work->count >= OURFS_V7_MUTATION_EDITS - 4) {
            r = flush_work(v, work);
            if (r != FS_OK) { return r; }
        }
    }
    /* Promote and attach staging_root while clearing root staging metadata in one final WAL commit. */
    unsigned char stage_root[OURFS_V7_SECTOR];
    r = inode_at_mut(v, work, stage_root_id, stage_root);
    if (r != FS_OK) { return r; }
    put64(stage_root, V7_DIRECTORY);
    put64(stage_root + 8, parent);
    memset(stage_root + INODE_STAGE_ORIGIN, 0, OURFS_V7_SECTOR - INODE_STAGE_ORIGIN);
    if (v->features & OURFS_V7_LARGE_INDEX) { put64(stage_root + INODE_SNAPSHOT, 1); }
    r = index_change(v, work, stage_root_id, stage_root, true);
    if (r != FS_OK) { return r; }
    r = inode_lba_mut(v, work, stage_root_id, &stage_lba);
    if (r != FS_OK) { return r; }
    r = stage(work, stage_lba, stage_root);
    if (r != FS_OK) { return r; }

    r = read_sector_staged(v, work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    memset(root + ROOT_STAGE_ROOT, 0, 32);
    r = stage(work, block_lba(v, v->inodes), root);
    if (r != FS_OK) { return r; }
    r = flush_work(v, work);
    if (r == FS_NO_SPACE) {
        enum fs_result cleanup = abort_staged_snapshot(v, work);
        if (cleanup != FS_OK) { return cleanup; }
    }
    return r;
}

/* Persistent mutations are serialized through publication. Reserve the exact
 * inode-table growth and directory-index bootstrap before staging any name. */
static enum fs_result snapshot_capacity(
    const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, unsigned source, unsigned total,
    uint64_t free_count)
{
    uint64_t nodes, logical_blocks;
    enum fs_result r = subtree_usage(v, work, source, &nodes, &logical_blocks);
    if (r != FS_OK) { return r; }
    ++nodes;
    unsigned ext = (total - v->inode_count) / OURFS_V7_INODE_EXT_SLOTS;
    uint64_t growth =
        nodes > free_count ? (nodes - free_count + OURFS_V7_INODE_EXT_SLOTS - 1) / OURFS_V7_INODE_EXT_SLOTS : 0;
    if (growth > max_ext_blocks(v) - ext) { return FS_NO_SPACE; }
    uint64_t blocks = growth;
    for (uint64_t i = ext; i < ext + growth; ++i) {
        if (i >= ROOT_DIRECT_EXT && (i - ROOT_DIRECT_EXT) % IND_ENTRIES_MAX == 0) { ++blocks; }
    }
    if (v->features & OURFS_V7_LARGE_INDEX) {
        unsigned char root[OURFS_V7_SECTOR];
        uint64_t lba = block_lba(v, v->inodes);
        r = read_sector_staged(v, work, lba, root);
        if (r != FS_OK) { return r; }
        if (!get64(root + ROOT_DIR_INDEX)) { ++blocks; }
        /* Reuse all available inode slots before expanding the table. */
        put64(root + ROOT_FREE_HINT, 2);
        r = stage(work, lba, root);
        if (r != FS_OK) { return r; }
    }
    struct ourfs_v7_space space;
    r = ourfs_v7_space_info(v, &space);
    return r != FS_OK ? r : blocks > space.free ? FS_NO_SPACE : FS_OK;
}

enum fs_result
ourfs_v7_snapshot(const struct ourfs_v7_volume *v, struct ourfs_v7_mutation *work, const char *from, const char *to)
{
    if (v->uid) { return FS_ACCESS; }
    enum fs_result r = mutation_begin(v, work);
    if (r != FS_OK) { return r; }
    unsigned source, parent, ignored;
    unsigned char inode[OURFS_V7_SECTOR], name[64];
    r = inode_at(v, 1, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode + ROOT_DELETE)) { return FS_BUSY; }
    r = lookup(v, from, &source, inode);
    if (r != FS_OK) { return r; }
    if (get64(inode) != V7_DIRECTORY) { return FS_NOT_DIR; }
    r = lookup(v, to, &ignored, inode);
    if (r != FS_NOT_FOUND) { return r == FS_OK ? FS_EXISTS : r; }
    r = parent_and_name(v, to, &parent, name);
    if (r != FS_OK) { return r; }

    unsigned total = total_inodes_mut(v, work);
    unsigned original[OURFS_V7_MUTATION_EDITS] = {source}, copy[OURFS_V7_MUTATION_EDITS];
    unsigned parents[OURFS_V7_MUTATION_EDITS];
    unsigned count = 1, free_count = 0;
    bool overflow = false;
    for (unsigned id = 2; id <= total; ++id) {
        r = inode_at(v, id, inode);
        if (r != FS_OK) { return r; }
        if (!get64(inode)) {
            if (free_count < OURFS_V7_MUTATION_EDITS) { copy[free_count] = id; }
            ++free_count;
        }
    }
    for (unsigned i = 0; i < count && !overflow; ++i) {
        for (unsigned id = 2; id <= total; ++id) {
            r = inode_at(v, id, inode);
            if (r != FS_OK) { return r; }
            uint64_t kind = get64(inode);
            if ((kind != V7_REGULAR && kind != V7_DIRECTORY) || get64(inode + 8) != original[i]) { continue; }
            if (count == OURFS_V7_MUTATION_EDITS) {
                overflow = true;
                break;
            }
            original[count] = id;
            parents[count++] = i;
        }
    }
    if (overflow || free_count < count || (v->features & OURFS_V7_LARGE_INDEX)) {
        r = snapshot_capacity(v, work, source, total, free_count);
        if (r != FS_OK) { return r; }
        return snapshot_staged(v, work, source, parent, name, total);
    }
    for (unsigned i = 0; i < count; ++i) {
        r = inode_at(v, original[i], inode);
        if (r != FS_OK) { return r; }
        memset(inode + INODE_STAGE_ORIGIN, 0, INODE_RADIX - INODE_STAGE_ORIGIN);
        memset(inode + INODE_QUOTA_NODES, 0, 16);
        put64(inode + 8, i ? copy[parents[i]] : parent);
        if (!i) { memcpy(inode + 32, name, sizeof(name)); }
        uint64_t lba = 0;
        r = inode_lba_mut(v, work, copy[i], &lba);
        if (r != FS_OK) { return r; }
        r = stage(work, lba, inode);
        if (r != FS_OK) { return r; }
    }
    return commit_mutation(v, work);
}

#include "ourfs_v7_repair.inc"

enum fs_result ourfs_v7_format(
    const struct block_device *device, uint64_t first, uint64_t sectors, unsigned inode_count, unsigned features)
{
    if (!device || !device->capacity_known || !device->write || !device->flush || first >= device->sectors ||
        sectors > device->sectors - first) {
        return FS_BAD_ARGUMENT;
    }
    if (!valid_features(features)) { return FS_UNSUPPORTED; }
    uint64_t blocks = sectors / OURFS_V7_BLOCK_SECTORS;
    if (!inode_count || inode_count > OURFS_V7_INODES || blocks < 16) { return FS_NO_SPACE; }
    uint64_t bits_per_block = OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR * 8;
    uint64_t bitmap_blocks = (blocks - 1) / bits_per_block + 1;
    uint64_t inodes_blk = 5, bitmap_blk = inodes_blk + inode_count, data_blk = bitmap_blk + bitmap_blocks;
    if (data_blk + 4 > blocks) { return FS_NO_SPACE; }
    unsigned journal_sectors = features ? 25u : 0;
    uint64_t journal_start = journal_sectors ? OURFS_V7_BLOCK_SECTORS : 0;
    unsigned char sector[OURFS_V7_SECTOR];
    /* Clear journal and inode table sectors unconditionally. */
    for (uint64_t s = OURFS_V7_BLOCK_SECTORS; s < bitmap_blk * OURFS_V7_BLOCK_SECTORS; ++s) {
        if (block_write(device, first + s, empty) != BLOCK_OK) { return FS_IO; }
    }
    memset(sector, 0, sizeof(sector));
    put64(sector, V7_DIRECTORY);
    put64(sector + 8, 1);
    if (features & OURFS_V7_OWNERS) { put64(sector + INODE_MODE, MODE_PRESENT | 0777); }
    if (block_write(device, first + inodes_blk * OURFS_V7_BLOCK_SECTORS, sector) != BLOCK_OK) { return FS_IO; }
    for (uint64_t b = 0; b < bitmap_blocks * OURFS_V7_BLOCK_SECTORS; ++b) {
        memset(sector, 0, sizeof(sector));
        uint64_t bit_base = b * OURFS_V7_SECTOR * 8;
        if (bit_base < data_blk) {
            uint64_t limit = data_blk - bit_base;
            if (limit > OURFS_V7_SECTOR * 8) { limit = OURFS_V7_SECTOR * 8; }
            for (uint64_t bit = 0; bit < limit; ++bit) { sector[bit / 8] |= (unsigned char)(1u << (bit % 8)); }
        }
        if (block_write(device, first + bitmap_blk * OURFS_V7_BLOCK_SECTORS + b, sector) != BLOCK_OK) { return FS_IO; }
    }
    memset(sector, 0, sizeof(sector));
    memcpy(sector, "OUROSFV7", 8);
    put64(sector + 8, blocks);
    put64(sector + 16, inodes_blk);
    put64(sector + 24, bitmap_blk);
    put64(sector + 32, data_blk);
    put64(sector + 40, inode_count);
    put64(sector + 48, journal_start);
    put64(sector + 56, journal_sectors);
    put64(sector + 64, features);
    if (block_write(device, first, sector) != BLOCK_OK || block_flush(device) != BLOCK_OK) { return FS_IO; }
    struct ourfs_v7_volume check;
    return ourfs_v7_volume_open(&check, device, first);
}
