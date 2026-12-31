/* MBR FAT32 partitions, 512-byte sectors and mirrored allocation tables. */
#include "fat32.h"
#include "partition.h"
#include <string.h>
static size_t text_length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static const char *last_char(const char *s, char ch)
{
    const char *result = NULL;
    for (; *s; ++s) {
        if (*s == ch) { result = s; }
    }
    return result;
}
static bool has_char(const char *s, unsigned ch)
{
    for (; *s; ++s) {
        if ((unsigned char)*s == ch) { return true; }
    }
    return false;
}
static uint16_t u16(const unsigned char *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t u32(const unsigned char *p) { return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16; }
static void put16(unsigned char *p, uint16_t n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}
static void put32(unsigned char *p, uint32_t n)
{
    put16(p, (uint16_t)n);
    put16(p + 2, (uint16_t)(n >> 16));
}
static bool valid_cluster(const struct fat32_volume *v, uint32_t c) { return c >= 2 && c < v->clusters + 2; }
static enum fs_result sector_window(const struct fat32_volume *v, uint32_t lba, unsigned char *data, unsigned count)
{
    if (lba < v->start || (uint64_t)lba - v->start >= v->sectors || count > v->sectors - (lba - v->start)) {
        return FS_CORRUPT;
    }
    return block_read_window(&v->device, lba, data, count) == BLOCK_OK ? FS_OK : FS_IO;
}
static enum fs_result sector(struct fat32_volume *v, uint32_t lba, unsigned char *data)
{ return sector_window(v, lba, data, 1); }
static unsigned read_window(size_t capacity, unsigned offset)
{
    size_t sectors = (capacity + offset % 512 + 511) / 512;
    return sectors > BLOCK_BATCH_SECTORS ? BLOCK_BATCH_SECTORS : (unsigned)sectors;
}
static bool fat_partition(const unsigned char *entry) { return entry[4] == 0x0b || entry[4] == 0x0c; }
static bool labelled(const struct block_device *device, const unsigned char *entry, const char *label)
{
    unsigned char b[512];
    uint32_t start = u32(entry + 8), total = u32(entry + 12);
    if (!fat_partition(entry) || !start || !total || (uint64_t)start + total > device->sectors ||
        block_read(device, start, b) != BLOCK_OK) {
        return false;
    }
    for (unsigned i = 0; i < 11; ++i) {
        if (b[71 + i] != (unsigned char)label[i]) { return false; }
    }
    return true;
}
static enum fs_result
mount_range(struct fat32_volume *v, const struct block_device *device, bool exchange, uint64_t first, uint64_t span)
{
    unsigned char b[512];
    if (!first || !span || first >= device->sectors || span > device->sectors - first || first > UINT32_MAX ||
        span > UINT32_MAX - first) {
        return FS_CORRUPT;
    }
    uint32_t start = (uint32_t)first, total = (uint32_t)span;
    if (block_read(device, start, b) != BLOCK_OK) { return FS_IO; }
    unsigned spc = b[13], fats = b[16];
    uint32_t reserved = u16(b + 14), fat = u32(b + 36), sectors = u32(b + 32);
    if (exchange) {
        if (fats != 2) { return FS_UNSUPPORTED; }
        const char label[] = "OUROSEXCHNG";
        for (unsigned i = 0; i < sizeof(label) - 1; ++i) {
            if (b[71 + i] != (unsigned char)label[i]) { return FS_UNSUPPORTED; }
        }
    }
    uint64_t overhead = (uint64_t)reserved + (uint64_t)fats * fat;
    if (b[510] != 0x55 || b[511] != 0xaa || u16(b + 11) != 512 || !spc || spc > 128 || (spc & (spc - 1)) || !reserved ||
        (fats != 1 && fats != 2) || !fat || !sectors || sectors > total || overhead >= sectors || u16(b + 17) ||
        u16(b + 19) || u16(b + 22) || u16(b + 42) || (u16(b + 40) & 0x80)) {
        return FS_UNSUPPORTED;
    }
    uint32_t clusters = (sectors - (uint32_t)overhead) / spc, root = u32(b + 44);
    if (clusters < 65525 || clusters > 0x0fffffed || (uint64_t)(clusters + 2) * 4 > (uint64_t)fat * 512 || root < 2 ||
        root >= clusters + 2) {
        return FS_CORRUPT;
    }
    *v = (struct fat32_volume){
        .device = *device,
        .start = start,
        .sectors = sectors,
        .fat_lba = start + reserved,
        .fat_sectors = fat,
        .data_lba = start + (uint32_t)overhead,
        .clusters = clusters,
        .root = root,
        .spc = spc,
        .fats = fats,
        .next_free = 2,
        .fsinfo = u16(b + 48),
        .backup = u16(b + 50),
        .ready = true};
    return FS_OK;
}

struct esp_selection {
    struct disk_partition part;
    unsigned count;
};
static void select_esp(const struct disk_partition *part, void *context)
{
    static const unsigned char esp[] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                        0xba, 0x4b, 0,    0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
    if (part->id.scheme != PARTITION_GPT) { return; }
    for (unsigned i = 0; i < sizeof(esp); ++i) {
        if (esp[i] != part->type[i]) { return; }
    }
    struct esp_selection *selector = context;
    selector->part = *part;
    ++selector->count;
}

/* One counter for all volumes: a remounted volume never reuses a value. */
static uint64_t namespace_generation;

enum fs_result fat32_mount_id(struct fat32_volume *v, const struct block_device *device, const struct partition_id *id)
{
    if (!v || !device || !id) { return FS_BAD_ARGUMENT; }
    *v = (struct fat32_volume){.generation = ++namespace_generation};
    struct disk_partition part;
    size_t index;
    enum partition_result r = partition_find(&device, 1, id, &index, &part);
    if (r == PARTITION_MISSING) { return FS_NOT_FOUND; }
    if (r != PARTITION_OK) { return r == PARTITION_IO ? FS_IO : FS_CORRUPT; }
    return mount_range(v, device, false, part.first, part.sectors);
}

static enum fs_result
mount_fat(struct fat32_volume *v, const struct block_device *device, bool exchange, unsigned partition)
{
    if (!v || !device) { return FS_BAD_ARGUMENT; }
    *v = (struct fat32_volume){0};
    unsigned char mbr[512];
    if (block_read(device, 0, mbr) != BLOCK_OK) { return FS_IO; }
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) { return FS_UNSUPPORTED; }
    for (unsigned i = 0; !exchange && !partition && i < 4; ++i) {
        if (mbr[450 + i * 16] != 0xee) { continue; }
        struct esp_selection esp = {0};
        enum partition_result r = partition_scan(device, select_esp, &esp);
        if (r != PARTITION_OK) { return r == PARTITION_IO ? FS_IO : FS_CORRUPT; }
        if (esp.count != 1) { return FS_UNSUPPORTED; }
        return mount_range(v, device, false, esp.part.first, esp.part.sectors);
    }
    const unsigned char *first = mbr + 446, *fourth = mbr + 494;
    bool ab = !exchange && fat_partition(first) && mbr[466] == 0xda && fat_partition(mbr + 478) &&
        fat_partition(fourth) &&
        (partition == 4 ? labelled(device, fourth, "OUROSB     ") : labelled(device, first, "OUROSA     "));
    if (!exchange && partition != 0 && partition != 1 && (partition != 4 || !ab)) { return FS_UNSUPPORTED; }
    unsigned matches = 0, slot = 4;
    uint32_t start = 0, total = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (exchange && i != 2) { continue; }
        if (ab && i != (partition == 4 ? 3u : 0u)) { continue; }
        if (!exchange && !ab && i == 2 && fat_partition(first)) { continue; }
        const unsigned char *p = mbr + 446 + i * 16;
        if (fat_partition(p) || (!exchange && i == 0 && p[4] == 0xef)) {
            ++matches;
            slot = i;
            start = u32(p + 8);
            total = u32(p + 12);
        }
    }
    if (matches != 1) { return FS_UNSUPPORTED; }
    if (!start || !total || (uint64_t)start + total > device->sectors || (uint64_t)start + total > UINT32_MAX) {
        return FS_CORRUPT;
    }
    if (exchange || ab) {
        if (!fat_partition(first)) { return FS_UNSUPPORTED; }
        for (unsigned i = 0; i < 4; ++i) {
            if (i == slot) { continue; }
            const unsigned char *entry = mbr + 446 + i * 16;
            uint64_t first = u32(entry + 8), last = first + u32(entry + 12);
            if (entry[4] &&
                (first == last || !first || last > device->sectors ||
                 (first < (uint64_t)start + total && start < last))) {
                return FS_CORRUPT;
            }
        }
    }
    return mount_range(v, device, exchange, start, total);
}
enum fs_result fat32_mount(struct fat32_volume *v, const struct block_device *device)
{ return fat32_mount_boot_slot(v, device, 0); }
enum fs_result fat32_mount_boot_slot(struct fat32_volume *v, const struct block_device *device, unsigned partition)
{ return mount_fat(v, device, false, partition); }
enum fs_result fat32_mount_exchange(struct fat32_volume *v, const struct block_device *device)
{ return mount_fat(v, device, true, 0); }
/* One FAT sector, loaded and compared with its copy once. Following a chain
 * through it costs one load per 128 clusters. lba 0 means empty. */
struct fat_window {
    uint32_t lba;
    unsigned char data[512];
};
static enum fs_result window_value(struct fat32_volume *v, struct fat_window *w, uint32_t current, uint32_t *next)
{
    if (!valid_cluster(v, current)) { return FS_CORRUPT; }
    uint32_t lba = v->fat_lba + current / 128;
    if (w->lba != lba) {
        w->lba = 0;
        enum fs_result r = sector(v, lba, w->data);
        if (r != FS_OK) { return r; }
        if (v->fats == 2) {
            unsigned char other[512];
            r = sector(v, lba + v->fat_sectors, other);
            if (r != FS_OK) { return r; }
            for (unsigned i = 0; i < 512; ++i) {
                if (w->data[i] != other[i]) { return FS_CORRUPT; }
            }
        }
        w->lba = lba;
    }
    *next = u32(w->data + (current % 128) * 4) & 0x0fffffff;
    return FS_OK;
}
static enum fs_result window_next(struct fat32_volume *v, struct fat_window *w, uint32_t current, uint32_t *next)
{
    enum fs_result r = window_value(v, w, current, next);
    if (r != FS_OK) { return r; }
    if (*next >= 0x0ffffff8) { return FS_OK; }
    return valid_cluster(v, *next) ? FS_OK : FS_CORRUPT;
}
static enum fs_result fat_value(struct fat32_volume *v, uint32_t current, uint32_t *next)
{
    struct fat_window w;
    w.lba = 0;
    return window_value(v, &w, current, next);
}
static enum fs_result next_cluster(struct fat32_volume *v, uint32_t current, uint32_t *next)
{
    struct fat_window w;
    w.lba = 0;
    return window_next(v, &w, current, next);
}
static bool equal_case(const char *a, const char *b)
{
    for (;;) {
        unsigned char x = (unsigned char)*a++, y = (unsigned char)*b++;
        if (x >= 'a' && x <= 'z') { x -= 32; }
        if (y >= 'a' && y <= 'z') { y -= 32; }
        if (x != y) { return false; }
        if (!x) { return true; }
    }
}
static unsigned char short_checksum(const unsigned char *name)
{
    unsigned char sum = 0;
    for (unsigned i = 0; i < 11; ++i) { sum = (unsigned char)((sum >> 1) + (sum << 7) + name[i]); }
    return sum;
}
static const unsigned char long_positions[] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
struct long_name {
    uint16_t chars[260];
    unsigned total, next;
    unsigned char checksum;
};
static void long_piece(struct long_name *name, const unsigned char *p)
{
    unsigned sequence = p[0] & 31;
    if (p[0] & 64) {
        name->total = sequence;
        name->next = sequence;
        name->checksum = p[13];
    }
    if (!sequence || sequence > 20 || (p[0] & 0xa0) || p[12] || u16(p + 26) || sequence != name->next ||
        p[13] != name->checksum) {
        name->total = 0;
        name->next = 0;
        return;
    }
    for (unsigned i = 0; i < 13; ++i) { name->chars[(sequence - 1) * 13 + i] = u16(p + long_positions[i]); }
    --name->next;
}
static bool long_text(const struct long_name *name, const unsigned char *p, char *out)
{
    if (!name->total || name->next || name->checksum != short_checksum(p)) { return false; }
    unsigned n = 0;
    for (unsigned i = 0; i < name->total * 13; ++i) {
        unsigned c = name->chars[i];
        if (!c) {
            if (!n) { return false; }
            while (++i < name->total * 13) {
                if (name->chars[i] != 0xffff) { return false; }
            }
            break;
        }
        if (c < 32 || c == 0xffff || c == '/' || c == '\\') { return false; }
        if (c >= 0xd800 && c <= 0xdbff) {
            if (++i >= name->total * 13 || name->chars[i] < 0xdc00 || name->chars[i] > 0xdfff) { return false; }
            c = 0x10000 + ((c - 0xd800) << 10) + (name->chars[i] - 0xdc00);
        } else if (c >= 0xdc00 && c <= 0xdfff) {
            return false;
        }
        unsigned count = c < 128 ? 1 : c < 2048 ? 2 : c < 65536 ? 3 : 4;
        if (count > FAT32_NAME_MAX - n) { return false; }
        static const unsigned char prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
        out[n] = (char)(prefix[count] | (c >> (6 * (count - 1))));
        for (unsigned k = 1; k < count; ++k) { out[n + k] = (char)(0x80 | ((c >> (6 * (count - 1 - k))) & 63)); }
        n += count;
    }
    out[n] = 0;
    return n != 0;
}
static enum fs_result directory(struct fat32_volume *v, uint32_t cluster, fat32_emit emit, void *context)
{
    if (!valid_cluster(v, cluster)) { return FS_CORRUPT; }
    uint32_t ordinal = 0, parent = cluster;
    struct long_name long_name = {0};
    for (unsigned chain = 0; chain < 4096 && chain < v->clusters; ++chain) {
        unsigned char data[512];
        for (unsigned s = 0; s < v->spc; ++s) {
            uint32_t lba = v->data_lba + (cluster - 2) * v->spc + s;
            enum fs_result r = sector(v, lba, data);
            if (r != FS_OK) { return r; }
            for (unsigned i = 0; i < 512; i += 32, ++ordinal) {
                const unsigned char *p = data + i;
                if (!p[0]) { return FS_OK; }
                if (p[0] != 0xe5 && p[11] == 0x0f) {
                    long_piece(&long_name, p);
                    continue;
                }
                unsigned pieces = long_name.total;
                long_name.total = 0;
                if (p[0] == 0xe5 || (p[11] & 8) || p[0] == '.') { continue; }
                if (p[11] & 0xc0) { return FS_CORRUPT; }
                struct fat32_entry e = {
                    .cluster = ((uint32_t)(u16(p + 20) & 0xfff) << 16) | u16(p + 26),
                    .size = u32(p + 28),
                    .directory = (p[11] & 16) != 0,
                    .readonly = (p[11] & 1) != 0,
                    .slot = ordinal,
                    .parent = parent,
                    .lba = lba,
                    .offset = i};
                unsigned n = 0, last = 8;
                while (last && p[last - 1] == ' ') { --last; }
                if (!last) { return FS_CORRUPT; }
                for (unsigned j = 0; j < last; ++j) {
                    if (p[j] < 33 || p[j] > 126 || p[j] == '/' || p[j] == '\\') { return FS_UNSUPPORTED; }
                    e.alias[n++] = (char)p[j];
                }
                last = 3;
                while (last && p[8 + last - 1] == ' ') { --last; }
                if (last) {
                    e.alias[n++] = '.';
                    for (unsigned j = 0; j < last; ++j) {
                        if (p[8 + j] < 33 || p[8 + j] > 126 || p[8 + j] == '/' || p[8 + j] == '\\') {
                            return FS_UNSUPPORTED;
                        }
                        e.alias[n++] = (char)p[8 + j];
                    }
                }
                long_name.total = pieces;
                if (long_text(&long_name, p, e.name)) {
                    e.long_slots = pieces;
                } else {
                    memcpy(e.name, e.alias, n + 1);
                }
                long_name.total = 0;
                long_name.next = 0;
                if ((e.directory || e.size) && !valid_cluster(v, e.cluster)) { return FS_CORRUPT; }
                if (!emit(&e, context)) { return FS_OK; }
            }
        }
        uint32_t next;
        enum fs_result r = next_cluster(v, cluster, &next);
        if (r != FS_OK) { return r; }
        if (next >= 0x0ffffff8) { return FS_OK; }
        cluster = next;
    }
    return FS_CORRUPT;
}
struct search {
    const char *name;
    struct fat32_entry entry;
    bool found;
};
static bool find_entry(const struct fat32_entry *entry, void *context)
{
    struct search *s = context;
    if (!equal_case(entry->name, s->name) && !equal_case(entry->alias, s->name)) { return true; }
    s->entry = *entry;
    s->found = true;
    return false;
}
enum fs_result fat32_lookup(struct fat32_volume *v, const char *path, struct fat32_entry *entry)
{
    if (!v || !v->ready) { return FS_NOT_READY; }
    if (!path || !entry) { return FS_BAD_ARGUMENT; }
    size_t length = 0;
    while (length < RAMFS_PATH_MAX && path[length]) { ++length; }
    if (length == RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
    if (!length || *path != '/') { return FS_INVALID_PATH; }
    struct fat32_entry current = {.directory = true, .cluster = v->root};
    const char *p = path;
    while (*p) {
        if (!current.directory) { return FS_NOT_DIR; }
        while (*p == '/') { ++p; }
        if (!*p) { break; }
        char name[FAT32_NAME_MAX + 1];
        unsigned n = 0;
        while (*p && *p != '/') {
            if (n >= FAT32_NAME_MAX) { return FS_NAME_TOO_LONG; }
            name[n++] = *p++;
        }
        name[n] = '\0';
        if (equal_case(name, ".") || equal_case(name, "..")) { return FS_INVALID_PATH; }
        struct search s = {.name = name};
        enum fs_result r = directory(v, current.cluster, find_entry, &s);
        if (r != FS_OK) { return r; }
        if (!s.found) { return FS_NOT_FOUND; }
        current = s.entry;
    }
    *entry = current;
    return FS_OK;
}
enum fs_result fat32_list(struct fat32_volume *v, const char *path, fat32_emit emit, void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    struct fat32_entry e;
    enum fs_result r = fat32_lookup(v, path, &e);
    if (r != FS_OK) { return r; }
    if (!e.directory) {
        (void)emit(&e, context);
        return FS_OK;
    }
    return directory(v, e.cluster, emit, context);
}
static enum fs_result index_chain(
    struct fat32_volume *v, const struct fat32_entry *entry, uint32_t *chain, unsigned capacity, unsigned *count)
{
    if (entry->directory) { return FS_IS_DIR; }
    uint64_t needed = ((uint64_t)entry->size + v->spc * 512 - 1) / (v->spc * 512);
    if (needed > capacity || needed > v->clusters) { return FS_FILE_TOO_LARGE; }
    uint32_t cluster = entry->cluster;
    struct fat_window window;
    window.lba = 0;
    for (unsigned i = 0; i < needed; ++i) {
        chain[i] = cluster;
        uint32_t next;
        enum fs_result r = window_next(v, &window, cluster, &next);
        if (r != FS_OK) { return r; }
        /* A loop cannot reach EOC at exactly the length from the directory. */
        if ((i + 1 == needed) != (next >= 0x0ffffff8)) { return FS_CORRUPT; }
        cluster = next;
    }
    *count = (unsigned)needed;
    return FS_OK;
}
enum fs_result fat32_contiguous_extent(struct fat32_volume *v, const char *path, struct fat32_extent *out)
{
    if (!out || !v || !v->ready) { return FS_BAD_ARGUMENT; }
    if (v->writable) { return FS_ACCESS; }
    struct fat32_entry entry;
    enum fs_result r = fat32_lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (entry.directory || !entry.size || entry.size % 512 || !valid_cluster(v, entry.cluster)) {
        return FS_BAD_ARGUMENT;
    }
    if (entry.size > 64u * 1024 * 1024) { return FS_FILE_TOO_LARGE; }
    uint32_t sectors = entry.size / 512, clusters = (sectors + v->spc - 1) / v->spc;
    uint32_t current = entry.cluster;
    for (unsigned i = 0; i < clusters; ++i) {
        uint32_t next;
        r = next_cluster(v, current, &next);
        if (r != FS_OK) { return r; }
        if (i + 1 == clusters ? next < 0x0ffffff8 : next != current + 1) { return FS_UNSUPPORTED; }
        current = next;
    }
    uint64_t first = (uint64_t)v->data_lba + (uint64_t)(entry.cluster - 2) * v->spc;
    if (first > UINT32_MAX || first + sectors > (uint64_t)v->start + v->sectors) { return FS_CORRUPT; }
    *out = (struct fat32_extent){v, (uint32_t)first, sectors};
    return FS_OK;
}

enum fs_result
fat32_extent_read_window(const struct fat32_extent *extent, uint32_t offset, unsigned char *bytes, unsigned count)
{
    if (!extent || !bytes || !count || offset >= extent->sectors || count > extent->sectors - offset) {
        return FS_BAD_ARGUMENT;
    }
    if (!extent->volume || !extent->volume->ready || extent->volume->writable) { return FS_NOT_READY; }
    for (unsigned i = 0; i < count; ++i) {
        enum fs_result result = sector_window(extent->volume, extent->first + offset + i, bytes + i * 512, count - i);
        if (result != FS_OK) { return result; }
    }
    return FS_OK;
}
enum fs_result fat32_extent_read(const struct fat32_extent *extent, uint32_t offset, unsigned char *bytes)
{ return fat32_extent_read_window(extent, offset, bytes, 1); }
enum { CHAIN_CLUSTERS = 32768 };
static enum fs_result plan_entry(struct fat32_volume *v, const struct fat32_entry *entry, struct fat32_read_plan *plan)
{
    plan->volume = NULL;
    if (entry->directory) { return FS_IS_DIR; }
    uint32_t cluster_bytes = v->spc * 512, cluster = entry->cluster, expected = 0;
    uint64_t needed = ((uint64_t)entry->size + cluster_bytes - 1) / cluster_bytes;
    if (needed > CHAIN_CLUSTERS || needed > v->clusters) { return FS_FILE_TOO_LARGE; }
    struct fat_window window;
    window.lba = 0;
    plan->bytes = entry->size;
    plan->runs = 0;
    /* A chain that ends right after the clusters its size needs has no loop. */
    for (uint32_t i = 0; i < needed; ++i) {
        uint32_t next;
        enum fs_result r = window_next(v, &window, cluster, &next);
        if (r != FS_OK) { return r; }
        if ((i + 1 == needed) != (next >= 0x0ffffff8)) { return FS_CORRUPT; }
        if (cluster != expected) {
            if (plan->runs == FAT32_PLAN_RUNS) { return FS_FILE_TOO_LARGE; }
            plan->run[plan->runs].sector = i * v->spc;
            plan->run[plan->runs++].lba = v->data_lba + (cluster - 2) * v->spc;
        }
        expected = cluster + 1;
        cluster = next;
    }
    plan->volume = v;
    return FS_OK;
}
enum fs_result fat32_plan_open(struct fat32_volume *v, const char *path, struct fat32_read_plan *plan)
{
    if (!plan) { return FS_BAD_ARGUMENT; }
    plan->volume = NULL;
    if (!v || !v->ready || !v->device.cached || v->device.check_media) { return FS_UNSUPPORTED; }
    struct fat32_entry entry;
    enum fs_result r = fat32_lookup(v, path, &entry);
    return r == FS_OK ? plan_entry(v, &entry, plan) : r;
}
enum fs_result fat32_open(struct fat32_volume *v, const char *path, struct fat32_file *file)
{
    if (!file || !path) { return FS_BAD_ARGUMENT; }
    file->ready = false;
    file->use_plan = false;
    enum fs_result r = fat32_lookup(v, path, &file->entry);
    if (r != FS_OK) { return r; }
    r = index_chain(v, &file->entry, file->chain, sizeof(file->chain) / sizeof(file->chain[0]), &file->clusters);
    if (r == FS_FILE_TOO_LARGE) {
        r = plan_entry(v, &file->entry, &file->plan);
        if (r == FS_OK) {
            file->use_plan = true;
            file->clusters = (file->entry.size - 1) / (v->spc * 512) + 1;
        }
    }
    if (r != FS_OK) { return r; }
    file->volume = v;
    file->ready = true;
    return FS_OK;
}
/* Where a sector of the file is, and how many follow it on the disk. */
static unsigned plan_locate(const struct fat32_read_plan *plan, uint32_t sector_index, uint32_t *lba)
{
    unsigned low = 0, high = plan->runs;
    while (high - low > 1) {
        unsigned middle = (low + high) / 2;
        if (plan->run[middle].sector <= sector_index) {
            low = middle;
        } else {
            high = middle;
        }
    }
    uint32_t end = low + 1 < plan->runs ? plan->run[low + 1].sector : (plan->bytes - 1) / 512 + 1;
    *lba = plan->run[low].lba + (sector_index - plan->run[low].sector);
    return end - sector_index;
}
enum fs_result fat32_plan_read(
    const struct fat32_read_plan *plan, uint32_t offset, void *buffer, size_t capacity, size_t *count, bool cache_only)
{
    if (!count || (!buffer && capacity)) { return FS_BAD_ARGUMENT; }
    *count = 0;
    if (!plan || !plan->volume || !plan->volume->ready || plan->runs > FAT32_PLAN_RUNS) { return FS_NOT_READY; }
    if (offset >= plan->bytes || !capacity) { return FS_OK; }
    if (capacity > plan->bytes - offset) { capacity = plan->bytes - offset; }
    unsigned char *out = buffer;
    size_t copied = 0;
    while (copied < capacity) {
        unsigned char sector_bytes[512];
        unsigned within = offset % 512;
        uint32_t lba, span = plan_locate(plan, offset / 512, &lba);
        if (cache_only) {
            if (!block_cache_peek(&plan->volume->device, lba, sector_bytes)) { return FS_NOT_READY; }
        } else {
            unsigned want = read_window(capacity - copied, offset);
            enum fs_result r = sector_window(plan->volume, lba, sector_bytes, span < want ? span : want);
            if (r != FS_OK) { return r; }
        }
        size_t chunk = 512 - within;
        if (chunk > capacity - copied) { chunk = capacity - copied; }
        for (size_t i = 0; i < chunk; ++i) { out[copied + i] = sector_bytes[within + i]; }
        copied += chunk;
        offset += (uint32_t)chunk;
    }
    *count = copied;
    return FS_OK;
}
enum fs_result
fat32_file_read(const struct fat32_file *f, uint32_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (!f || !f->ready || !f->volume || !f->volume->ready) { return FS_NOT_READY; }
    if (f->use_plan) { return fat32_plan_read(&f->plan, offset, buffer, capacity, count, false); }
    if (!count || (!buffer && capacity)) { return FS_BAD_ARGUMENT; }
    *count = 0;
    if (offset >= f->entry.size || !capacity) { return FS_OK; }
    if (capacity > f->entry.size - offset) { capacity = f->entry.size - offset; }
    unsigned char *out = buffer;
    struct fat32_volume *v = f->volume;
    while (*count < capacity) {
        unsigned index = offset / (v->spc * 512), within = offset % (v->spc * 512);
        if (index >= f->clusters || !valid_cluster(v, f->chain[index])) { return FS_CORRUPT; }
        unsigned span = v->spc - within / 512, want = read_window(capacity - *count, offset);
        for (unsigned i = index + 1; span < want && i < f->clusters && f->chain[i] == f->chain[i - 1] + 1; ++i) {
            span += v->spc;
        }
        unsigned char data[512];
        enum fs_result r = sector_window(
            v, v->data_lba + (f->chain[index] - 2) * v->spc + within / 512, data, span < want ? span : want);
        if (r != FS_OK) { return r; }
        size_t n = 512 - offset % 512;
        if (n > capacity - *count) { n = capacity - *count; }
        for (size_t i = 0; i < n; ++i) { out[*count + i] = data[offset % 512 + i]; }
        *count += n;
        offset += (uint32_t)n;
    }
    return FS_OK;
}
enum fs_result fat32_read(
    struct fat32_volume *v, const struct fat32_entry *e, uint32_t offset, void *buffer, size_t capacity, size_t *count)
{
    if (!v || !v->ready) { return FS_NOT_READY; }
    if (!e || !count || (!buffer && capacity)) { return FS_BAD_ARGUMENT; }
    *count = 0;
    if (e->directory) { return FS_IS_DIR; }
    if (offset >= e->size || !capacity) { return FS_OK; }
    if (!valid_cluster(v, e->cluster)) { return FS_CORRUPT; }
    if (capacity > e->size - offset) { capacity = e->size - offset; }
    uint32_t cluster = e->cluster, cluster_bytes = v->spc * 512, skip = offset / cluster_bytes;
    uint64_t needed = ((uint64_t)e->size + cluster_bytes - 1) / cluster_bytes;
    if (needed > CHAIN_CLUSTERS || needed > v->clusters) { return FS_FILE_TOO_LARGE; }
    struct fat_window window;
    window.lba = 0;
    uint32_t check = cluster;
    for (uint64_t i = 0; i < needed; ++i) {
        uint32_t next;
        enum fs_result r = window_next(v, &window, check, &next);
        if (r != FS_OK) { return r; }
        if (i + 1 == needed) {
            if (next < 0x0ffffff8) { return FS_CORRUPT; }
        } else {
            if (next >= 0x0ffffff8) { return FS_CORRUPT; }
            check = next;
        }
    }
    /* Bound random-offset traversal; streamed commands also cap total bytes. */
    if (skip >= CHAIN_CLUSTERS) { return FS_FILE_TOO_LARGE; }
    for (uint32_t i = 0; i < skip; ++i) {
        uint32_t next;
        enum fs_result r = window_next(v, &window, cluster, &next);
        if (r != FS_OK) { return r; }
        if (next >= 0x0ffffff8) { return FS_CORRUPT; }
        cluster = next;
    }
    uint32_t within = offset % cluster_bytes;
    unsigned chain = 0;
    unsigned char *out = buffer;
    while (*count < capacity) {
        unsigned span = 1;
        if (v->device.cached && v->device.read_batch) {
            unsigned want = read_window(capacity - *count, within);
            uint32_t last = cluster;
            span = v->spc - within / 512;
            while (span < want) {
                uint32_t next;
                enum fs_result r = next_cluster(v, last, &next);
                if (r != FS_OK) { return r; }
                if (!valid_cluster(v, next) || next != last + 1) { break; }
                span += v->spc;
                last = next;
            }
            if (span > want) { span = want; }
        }
        unsigned char data[512];
        enum fs_result r = sector_window(v, v->data_lba + (cluster - 2) * v->spc + within / 512, data, span);
        if (r != FS_OK) { return r; }
        size_t n = 512 - within % 512;
        if (n > capacity - *count) { n = capacity - *count; }
        for (size_t i = 0; i < n; ++i) { out[*count + i] = data[within % 512 + i]; }
        *count += n;
        within += (uint32_t)n;
        if (*count < capacity && within == cluster_bytes) {
            uint32_t next;
            r = next_cluster(v, cluster, &next);
            if (r != FS_OK) { return r; }
            if (next >= 0x0ffffff8 || ++chain >= CHAIN_CLUSTERS) { return FS_CORRUPT; }
            cluster = next;
            within = 0;
        }
    }
    return FS_OK;
}

enum { FAT_EOC = 0x0fffffff, FAT_CLUSTERS_PER_FILE = 32768 };

static enum fs_result write_sector(struct fat32_volume *v, uint32_t lba, const unsigned char *bytes)
{
    if (lba < v->start || lba - v->start >= v->sectors) { return FS_CORRUPT; }
    if (block_write(&v->device, lba, bytes) == BLOCK_OK) { return FS_OK; }
    v->failed = true;
    return FS_IO;
}
static enum fs_result flush(struct fat32_volume *v)
{
    if (block_flush(&v->device) == BLOCK_OK) { return FS_OK; }
    v->failed = true;
    return FS_IO;
}
static enum fs_result invalidate_fsinfo(struct fat32_volume *v, uint32_t offset)
{
    if (!offset || offset >= v->fat_lba - v->start) { return FS_OK; }
    unsigned char sector_bytes[512];
    uint32_t lba = v->start + offset;
    enum fs_result r = sector(v, lba, sector_bytes);
    if (r != FS_OK) { return r; }
    if (u32(sector_bytes) != 0x41615252 || u32(sector_bytes + 484) != 0x61417272 ||
        u32(sector_bytes + 508) != 0xaa550000) {
        return FS_OK;
    }
    put32(sector_bytes + 488, UINT32_MAX);
    put32(sector_bytes + 492, UINT32_MAX);
    return write_sector(v, lba, sector_bytes);
}
static bool marked(const unsigned char *bits, uint32_t cluster)
{ return (bits[cluster / 8] & (1u << (cluster % 8))) != 0; }

static void mark(unsigned char *bits, uint32_t cluster) { bits[cluster / 8] |= 1u << (cluster % 8); }

size_t fat32_check_workspace(const struct fat32_volume *v)
{ return v && v->ready ? 3 * (((size_t)v->clusters + 9) / 8) : 0; }

static enum fs_result check_chain(
    struct fat32_volume *v, unsigned char *used, unsigned char *dirs, uint32_t first, uint32_t expected,
    uint32_t *pending)
{
    uint32_t count = 0, cluster = first;
    bool ended = false;
    do {
        if (!valid_cluster(v, cluster) || marked(used, cluster)) { return FS_CORRUPT; }
        mark(used, cluster);
        ++count;
        if (!dirs && count > expected) { return FS_CORRUPT; }
        if (dirs && !ended) {
            for (unsigned i = 0; i < v->spc && !ended; ++i) {
                unsigned char row[512];
                enum fs_result r = sector(v, v->data_lba + (cluster - 2) * v->spc + i, row);
                if (r != FS_OK) { return r; }
                for (unsigned offset = 0; offset < 512; offset += 32) {
                    const unsigned char *entry = row + offset;
                    unsigned attr = entry[11];
                    if (!entry[0]) {
                        ended = true;
                        break;
                    }
                    if (entry[0] == 0xe5 || attr == 15 || (attr & 8)) { continue; }
                    if (entry[0] == '.' && (entry[1] == ' ' || (entry[1] == '.' && entry[2] == ' '))) { continue; }
                    if (attr & 0xc0) { return FS_CORRUPT; }
                    uint32_t target = (uint32_t)u16(entry + 20) << 16 | u16(entry + 26);
                    uint32_t bytes = u32(entry + 28);
                    if (attr & 16) {
                        if (bytes || !valid_cluster(v, target) || marked(used, target) || marked(dirs, target)) {
                            return FS_CORRUPT;
                        }
                        mark(dirs, target);
                        if (target < *pending) { *pending = target; }
                    } else if (target || bytes) {
                        uint32_t per_cluster = v->spc * 512;
                        uint32_t blocks = bytes / per_cluster + (bytes % per_cluster != 0);
                        r = check_chain(v, used, NULL, target, blocks, NULL);
                        if (r != FS_OK) { return r; }
                    }
                }
            }
        }
        enum fs_result r = fat_value(v, cluster, &cluster);
        if (r != FS_OK) { return r; }
    } while (cluster < 0x0ffffff8);
    return dirs || count == expected ? FS_OK : FS_CORRUPT;
}

static enum fs_result check_tree(struct fat32_volume *v, unsigned char *used, unsigned char *dirs, size_t bytes)
{
    memset(used, 0, bytes);
    memset(dirs, 0, bytes);
    mark(dirs, v->root);
    uint32_t pending = v->root;
    while (pending <= v->clusters + 1) {
        uint32_t dir = pending++;
        if (!marked(dirs, dir)) { continue; }
        dirs[dir / 8] &= ~(1u << (dir % 8));
        enum fs_result r = check_chain(v, used, dirs, dir, 0, &pending);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}

static uint32_t normalized(uint32_t entry, const unsigned char *used, uint32_t cluster)
{ return entry == 0x0ffffff7 || marked(used, cluster) ? entry : 0; }

static enum fs_result check_fat_table(
    struct fat32_volume *v, const unsigned char *used[2], unsigned source, bool repair, bool apply,
    uint32_t *free_count, uint32_t *first_free)
{
    *free_count = 0;
    *first_free = UINT32_MAX;
    for (uint32_t i = 0; i < v->fat_sectors; ++i) {
        unsigned char row[2][512], updated[512];
        uint32_t lba = v->fat_lba + i;
        enum fs_result r = sector(v, lba, row[0]);
        if (r != FS_OK) { return r; }
        if (v->fats == 2) {
            r = sector(v, lba + v->fat_sectors, row[1]);
            if (r != FS_OK) { return r; }
            if (!repair) {
                for (unsigned j = 0; j < 512; ++j) {
                    if (row[0][j] != row[1][j]) { return FS_CORRUPT; }
                }
            }
        }
        if (!i && ((u32(row[source]) & 0x0fffffff) < 0x0ffffff8 || (u32(row[source] + 4) & 0x03ffffff) != 0x03ffffff)) {
            return FS_CORRUPT;
        }
        memcpy(updated, row[source], sizeof(updated));
        for (unsigned j = 0; j < 128; ++j) {
            uint64_t wide = (uint64_t)i * 128 + j;
            if (wide < 2 || wide > v->clusters + 1u) { continue; }
            uint32_t cluster = (uint32_t)wide;
            uint32_t word = u32(row[source] + 4 * j), entry = word & 0x0fffffff;
            uint32_t selected = normalized(entry, used[source], cluster);
            if (!repair && selected != entry) { return FS_CORRUPT; }
            if (repair && v->fats == 2) {
                uint32_t peer = u32(row[1 - source] + 4 * j) & 0x0fffffff;
                if (used[1 - source]) {
                    peer = normalized(peer, used[1 - source], cluster);
                    if (peer != selected && (peer < 0x0ffffff8 || selected < 0x0ffffff8) &&
                        !((peer == 0x0ffffff7 && !selected) || (!peer && selected == 0x0ffffff7))) {
                        return FS_CORRUPT;
                    }
                }
                if (peer == 0x0ffffff7) {
                    if (selected && selected != peer) { return FS_CORRUPT; }
                    selected = peer;
                }
            }
            put32(updated + j * 4, (word & 0xf0000000u) | selected);
            if (!selected) {
                ++*free_count;
                if (*first_free == UINT32_MAX) { *first_free = cluster; }
            }
        }
        if (apply) {
            for (unsigned j = 0; j < v->fats; ++j) {
                unsigned mirror = j ? source : v->fats - 1 - source;
                bool changed = false;
                for (unsigned k = 0; k < 512; ++k) { changed |= row[mirror][k] != updated[k]; }
                if (changed) {
                    r = write_sector(v, lba + mirror * v->fat_sectors, updated);
                    if (r != FS_OK) { return r; }
                    if (!j && v->fats > 1 && block_flush(&v->device) != BLOCK_OK) { return FS_IO; }
                }
            }
        }
    }
    return FS_OK;
}

enum fs_result fat32_check(struct fat32_volume *v, void *workspace, size_t bytes, bool repair)
{
    if (!v || !v->ready || v->failed) { return FS_NOT_READY; }
    size_t needed = fat32_check_workspace(v);
    if (!workspace || bytes < needed) { return FS_NO_MEMORY; }
    if (repair && (v->writable || !v->device.write || !v->device.flush)) { return FS_BUSY; }
    size_t span = needed / 3;
    unsigned char *first = workspace, *second = first + span, *dirs = second + span;
    const unsigned char *maps[2] = {first, NULL};
    unsigned source = 0;
    if (repair && v->fats == 2) {
        struct fat32_volume single = *v;
        single.fats = 1;
        enum fs_result left = check_tree(&single, first, dirs, span);
        single.fat_lba += single.fat_sectors;
        enum fs_result right = check_tree(&single, second, dirs, span);
        if (left == FS_IO || right == FS_IO) { return FS_IO; }
        if (left != FS_OK && right != FS_OK) { return FS_CORRUPT; }
        if (left != FS_OK) {
            source = 1;
            maps[0] = NULL;
        }
        if (right == FS_OK) { maps[1] = second; }
    } else {
        enum fs_result r = check_tree(v, first, dirs, span);
        if (r != FS_OK) { return r; }
    }
    uint32_t free_count, hint;
    enum fs_result r = check_fat_table(v, maps, source, repair, false, &free_count, &hint);
    if (r != FS_OK || !repair) { return r; }
    r = check_fat_table(v, maps, source, true, true, &free_count, &hint);
    if (r != FS_OK) { return r; }
    uint32_t offsets[] = {v->fsinfo, (uint32_t)v->fsinfo + v->backup};
    unsigned copies = v->backup ? 2 : 1;
    for (unsigned i = 0; i < copies; ++i) {
        uint32_t offset = offsets[i];
        if (!v->fsinfo || offset >= v->fat_lba - v->start) { continue; }
        unsigned char row[512];
        r = sector(v, v->start + offset, row);
        if (r != FS_OK) { return r; }
        if (u32(row) != 0x41615252 || u32(row + 484) != 0x61417272 || u32(row + 508) != 0xaa550000) { continue; }
        put32(row + 488, free_count);
        put32(row + 492, hint);
        r = write_sector(v, v->start + offset, row);
        if (r != FS_OK) { return r; }
    }
    return flush(v);
}

enum fs_result fat32_enable_writes(struct fat32_volume *v)
{
    if (!v || !v->ready) { return FS_NOT_READY; }
    if (v->failed) { return FS_IO; }
    if (!v->device.capacity_known || !v->device.write || !v->device.flush) { return FS_READ_ONLY; }
    if (v->writable) { return FS_OK; }
    enum fs_result r = flush(v);
    if (r == FS_OK) { r = invalidate_fsinfo(v, v->fsinfo); }
    if (r == FS_OK && v->backup && v->fsinfo) { r = invalidate_fsinfo(v, v->backup + v->fsinfo); }
    if (r == FS_OK) { r = flush(v); }
    v->writable = r == FS_OK;
    return r;
}
static enum fs_result fat_set(struct fat32_volume *v, uint32_t cluster, uint32_t value)
{
    unsigned char bytes[512];
    uint32_t before;
    enum fs_result r = fat_value(v, cluster, &before);
    if (r != FS_OK) {
        v->failed = true;
        return r;
    }
    uint32_t lba = v->fat_lba + cluster / 128;
    r = sector(v, lba, bytes);
    if (r != FS_OK) {
        v->failed = true;
        return r;
    }
    unsigned at = cluster % 128 * 4;
    put32(bytes + at, (u32(bytes + at) & 0xf0000000) | value);
    for (unsigned i = 0; i < v->fats; ++i) {
        r = write_sector(v, lba + i * v->fat_sectors, bytes);
        if (r != FS_OK) { return r; }
    }
    return FS_OK;
}
static enum fs_result allocate_cluster(struct fat32_volume *v, uint32_t *cluster)
{
    for (uint32_t i = 0; i < v->clusters; ++i) {
        uint32_t candidate = v->next_free, value;
        if (++v->next_free == v->clusters + 2) { v->next_free = 2; }
        enum fs_result r = fat_value(v, candidate, &value);
        if (r != FS_OK) { return r; }
        if (!value) {
            r = fat_set(v, candidate, FAT_EOC);
            if (r == FS_OK) { *cluster = candidate; }
            return r;
        }
    }
    return FS_NO_SPACE;
}
static uint32_t cluster_lba(const struct fat32_volume *v, uint32_t cluster)
{ return v->data_lba + (cluster - 2) * v->spc; }

static enum fs_result free_chain(struct fat32_volume *v, uint32_t cluster, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t next;
        enum fs_result r = next_cluster(v, cluster, &next);
        if (r != FS_OK) { return r; }
        r = fat_set(v, cluster, 0);
        if (r != FS_OK) { return r; }
        if (next >= 0x0ffffff8) { return flush(v); }
        cluster = next;
    }
    return count ? FS_CORRUPT : FS_OK;
}
static enum fs_result checked_chain(struct fat32_volume *v, const struct fat32_entry *entry, uint32_t *count)
{
    uint32_t bytes = v->spc * 512;
    *count = entry->size / bytes + (entry->size % bytes != 0);
    if (*count > FAT_CLUSTERS_PER_FILE) { return FS_FILE_TOO_LARGE; }
    if (!*count && entry->cluster) { return FS_CORRUPT; }
    uint32_t cluster = entry->cluster;
    for (uint32_t i = 0; i < *count; ++i) {
        uint32_t next;
        enum fs_result r = next_cluster(v, cluster, &next);
        if (r != FS_OK) { return r; }
        if ((i + 1 == *count) != (next >= 0x0ffffff8)) { return FS_CORRUPT; }
        cluster = next;
    }
    return FS_OK;
}
static enum fs_result directory_sector(struct fat32_volume *v, uint32_t cluster, uint32_t slot, uint32_t *lba)
{
    unsigned per_cluster = v->spc * 16;
    for (uint32_t i = slot / per_cluster; i; --i) {
        uint32_t next;
        enum fs_result r = next_cluster(v, cluster, &next);
        if (r != FS_OK) { return r; }
        if (next >= 0x0ffffff8) { return FS_NOT_FOUND; }
        cluster = next;
    }
    *lba = cluster_lba(v, cluster) + slot % per_cluster / 16;
    return FS_OK;
}
static enum fs_result put_slot(struct fat32_volume *v, uint32_t parent, uint32_t slot, const unsigned char *entry)
{
    v->generation = ++namespace_generation;
    uint32_t lba;
    enum fs_result r = directory_sector(v, parent, slot, &lba);
    if (r != FS_OK) { return r; }
    unsigned char bytes[512];
    r = sector(v, lba, bytes);
    if (r != FS_OK) { return r; }
    unsigned at = (slot % 16) * 32;
    if (entry) {
        memcpy(bytes + at, entry, 32);
    } else {
        bytes[at] = 0xe5;
    }
    return write_sector(v, lba, bytes);
}
static enum fs_result find_slots(struct fat32_volume *v, uint32_t parent, unsigned need, uint32_t *slot)
{
    uint32_t cluster = parent;
    unsigned run = 0;
    uint32_t index = 0;
    bool past_end = false;
    for (unsigned chain = 0; chain < 4096 && chain < v->clusters; ++chain) {
        for (unsigned s = 0; s < v->spc; ++s) {
            unsigned char bytes[512];
            enum fs_result r = sector(v, cluster_lba(v, cluster) + s, bytes);
            if (r != FS_OK) { return r; }
            for (unsigned i = 0; i < 512; i += 32, ++index) {
                if (!bytes[i]) { past_end = true; }
                if (past_end || bytes[i] == 0xe5) {
                    ++run;
                } else {
                    run = 0;
                }
                if (run == need) {
                    *slot = index + 1 - need;
                    if (!past_end) { return FS_OK; }
                    unsigned char end[32] = {0};
                    r = put_slot(v, parent, index + 1, end);
                    return r == FS_NOT_FOUND ? FS_OK : r;
                }
            }
        }
        uint32_t next;
        enum fs_result r = next_cluster(v, cluster, &next);
        if (r != FS_OK) { return r; }
        if (next >= 0x0ffffff8) {
            if (chain + 1 >= 4096 || chain + 1 >= v->clusters) { return FS_NO_SPACE; }
            r = allocate_cluster(v, &next);
            if (r != FS_OK) { return r; }
            unsigned char blank[512] = {0};
            for (unsigned s = 0; s < v->spc; ++s) {
                r = write_sector(v, cluster_lba(v, next) + s, blank);
                if (r != FS_OK) { return r; }
            }
            r = flush(v);
            if (r != FS_OK) { return r; }
            r = fat_set(v, cluster, next);
            if (r != FS_OK) { return r; }
        }
        cluster = next;
    }
    return FS_CORRUPT;
}
static bool short_char(unsigned c)
{ return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || has_char("$%'-_@`~!(){}^#&", c); }
static unsigned upper(unsigned c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static void alias_text(const unsigned char *raw, char *name)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 8 && raw[i] != ' '; ++i) { name[n++] = (char)raw[i]; }
    if (raw[8] != ' ') {
        name[n++] = '.';
        for (unsigned i = 8; i < 11 && raw[i] != ' '; ++i) { name[n++] = (char)raw[i]; }
    }
    name[n] = 0;
}
static enum fs_result
make_alias(struct fat32_volume *v, uint32_t parent, const char *name, unsigned char *raw, bool *long_entry)
{
    const char *dot = last_char(name, '.');
    size_t base = dot && dot != name ? (size_t)(dot - name) : text_length(name);
    size_t extension = dot && dot != name ? text_length(dot + 1) : 0;
    memset(raw, ' ', 11);
    bool direct = base <= 8 && extension <= 3;
    for (size_t i = 0; i < base && i < 8; ++i) {
        unsigned c = upper((unsigned char)name[i]);
        direct = direct && short_char(c);
        raw[i] = (unsigned char)(short_char(c) ? c : '_');
    }
    for (size_t i = 0; i < extension && i < 3; ++i) {
        unsigned c = upper((unsigned char)dot[1 + i]);
        direct = direct && short_char(c);
        raw[8 + i] = (unsigned char)(short_char(c) ? c : '_');
    }
    char display[13];
    if (direct) {
        alias_text(raw, display);
        unsigned at = 0;
        while (name[at] && name[at] == display[at]) { ++at; }
        *long_entry = name[at] != display[at];
        return FS_OK;
    }
    *long_entry = true;
    for (unsigned serial = 1; serial <= 999999; ++serial) {
        unsigned n = serial, length = 1;
        while (n >= 10) {
            n /= 10;
            ++length;
        }
        unsigned prefix = (unsigned)(base < 7 - length ? base : 7 - length);
        memset(raw + prefix, ' ', 8 - prefix);
        raw[prefix] = '~';
        n = serial;
        for (unsigned i = length; i; --i) {
            raw[prefix + i] = (unsigned char)('0' + n % 10);
            n /= 10;
        }
        alias_text(raw, display);
        struct search found = {.name = display};
        enum fs_result r = directory(v, parent, find_entry, &found);
        if (r != FS_OK) { return r; }
        if (!found.found) { return FS_OK; }
    }
    return FS_NO_SPACE;
}
static unsigned encode_name(const char *text, uint16_t *name)
{
    unsigned n = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        unsigned c = *p++, continuation = 0, min = 0;
        if (c >= 0xc2 && c <= 0xdf) {
            continuation = 1;
            c &= 31;
            min = 128;
        } else if (c >= 0xe0 && c <= 0xef) {
            continuation = 2;
            c &= 15;
            min = 2048;
        } else if (c >= 0xf0 && c <= 0xf4) {
            continuation = 3;
            c &= 7;
            min = 65536;
        } else if (c >= 128) {
            return 0;
        }
        while (continuation--) {
            if ((*p & 0xc0) != 0x80) { return 0; }
            c = (c << 6) | (*p++ & 63);
        }
        if (c < min || c < 32 || c == 127 || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff) ||
            has_char("\"*/:<>?\\|", c)) {
            return 0;
        }
        if (n + (c >= 65536 ? 2u : 1u) > FAT32_NAME_MAX) { return 0; }
        if (c >= 65536) {
            c -= 65536;
            name[n++] = (uint16_t)(0xd800 + (c >> 10));
            c = 0xdc00 + (c & 1023);
        }
        name[n++] = (uint16_t)c;
    }
    return n && name[n - 1] != ' ' && name[n - 1] != '.' ? n : 0;
}
static enum fs_result install_entry(
    struct fat32_volume *v, uint32_t parent, uint32_t slot, unsigned char raw[32], const uint16_t *name,
    unsigned length, unsigned pieces)
{
    for (unsigned i = pieces; i; --i) {
        unsigned char part[32] = {0};
        part[0] = (unsigned char)(i | (i == pieces ? 64 : 0));
        part[11] = 15;
        part[13] = short_checksum(raw);
        for (unsigned j = 0; j < 13; ++j) {
            unsigned at = (i - 1) * 13 + j;
            put16(part + long_positions[j], at < length ? name[at] : at == length ? 0 : 0xffff);
        }
        enum fs_result r = put_slot(v, parent, slot++, part);
        if (r != FS_OK) { return r; }
    }
    return put_slot(v, parent, slot, raw);
}
static enum fs_result writable(struct fat32_volume *v)
{
    if (!v || !v->ready) { return FS_NOT_READY; }
    if (v->failed) { return FS_IO; }
    return v->writable ? FS_OK : FS_READ_ONLY;
}
struct fat_batch {
    uint32_t fat_sec;
    unsigned char data[512];
    bool valid, dirty;
};
static enum fs_result fat_batch_flush(struct fat32_volume *v, struct fat_batch *b)
{
    if (!b->valid || !b->dirty) { return FS_OK; }
    uint32_t lba = v->fat_lba + b->fat_sec;
    enum fs_result r = write_sector(v, lba, b->data);
    if (r == FS_OK && v->fats == 2) { r = write_sector(v, lba + v->fat_sectors, b->data); }
    if (r == FS_OK) { b->dirty = false; }
    return r;
}
static enum fs_result fat_batch_load(struct fat32_volume *v, struct fat_batch *b, uint32_t fat_sec)
{
    if (b->valid && b->fat_sec == fat_sec) { return FS_OK; }
    enum fs_result r = fat_batch_flush(v, b);
    if (r != FS_OK) { return r; }
    uint32_t lba = v->fat_lba + fat_sec;
    r = sector(v, lba, b->data);
    if (r == FS_OK && v->fats == 2) {
        unsigned char other[512];
        r = sector(v, lba + v->fat_sectors, other);
        if (r == FS_OK) {
            for (unsigned i = 0; i < 512; ++i) {
                if (b->data[i] != other[i]) {
                    r = FS_CORRUPT;
                    break;
                }
            }
        }
    }
    if (r == FS_OK) {
        b->fat_sec = fat_sec;
        b->valid = true;
        b->dirty = false;
    }
    return r;
}
static enum fs_result fat_batch_set(struct fat32_volume *v, struct fat_batch *b, uint32_t cluster, uint32_t value)
{
    if (!valid_cluster(v, cluster)) { return FS_CORRUPT; }
    enum fs_result r = fat_batch_load(v, b, cluster / 128u);
    if (r != FS_OK) { return r; }
    unsigned at = (cluster % 128u) * 4u;
    put32(b->data + at, (u32(b->data + at) & 0xf0000000u) | value);
    b->dirty = true;
    return FS_OK;
}
static enum fs_result batch_allocate(struct fat32_volume *v, struct fat_batch *b, uint32_t *cluster)
{
    for (uint32_t i = 0; i < v->clusters; ++i) {
        uint32_t candidate = v->next_free;
        if (++v->next_free == v->clusters + 2) { v->next_free = 2; }
        enum fs_result r = fat_batch_load(v, b, candidate / 128u);
        if (r != FS_OK) { return r; }
        uint32_t val = u32(b->data + (candidate % 128u) * 4u) & 0x0fffffffu;
        if (!val) {
            put32(b->data + (candidate % 128u) * 4u, (u32(b->data + (candidate % 128u) * 4u) & 0xf0000000u) | FAT_EOC);
            b->dirty = true;
            *cluster = candidate;
            return FS_OK;
        }
    }
    return FS_NO_SPACE;
}
enum fs_result fat32_stream_open(struct fat32_volume *v, const struct fat32_entry *entry, struct fat32_stream *stream)
{
    if (!v || !v->ready || !entry || !stream) { return FS_BAD_ARGUMENT; }
    if (entry->directory) { return FS_IS_DIR; }
    if (entry->size && (!valid_cluster(v, entry->cluster) || entry->size > (uint64_t)v->clusters * v->spc * 512)) {
        return FS_CORRUPT;
    }
    *stream = (struct fat32_stream){.volume = v, .cluster = entry->cluster, .remaining = entry->size};
    return FS_OK;
}

enum fs_result fat32_stream_read(struct fat32_stream *stream, void *buffer, size_t bytes)
{
    if (!stream || !stream->volume || bytes > stream->remaining || (bytes && !buffer)) { return FS_BAD_ARGUMENT; }
    struct fat32_volume *v = stream->volume;
    unsigned char *out = buffer;
    while (bytes) {
        unsigned char sector_bytes[512];
        unsigned offset = stream->within % 512;
        size_t count = 512 - offset;
        if (count > bytes) { count = bytes; }
        unsigned char *data = count == 512 ? out : sector_bytes;
        enum fs_result r = sector(v, cluster_lba(v, stream->cluster) + stream->within / 512, data);
        if (r != FS_OK) { return r; }
        if (data != out) { memcpy(out, data + offset, count); }
        stream->within += (uint32_t)count;
        stream->remaining -= (uint32_t)count;
        if (!stream->remaining || stream->within == v->spc * 512) {
            uint32_t next;
            r = next_cluster(v, stream->cluster, &next);
            if (r != FS_OK) { return r; }
            if (stream->remaining ? !valid_cluster(v, next) : next < 0x0ffffff8) { return FS_CORRUPT; }
            stream->cluster = next;
            stream->within = 0;
        }
        out += count;
        bytes -= count;
    }
    return FS_OK;
}

static enum fs_result new_contents(
    struct fat32_volume *v, const struct fat32_entry *old, uint32_t size, uint32_t offset, const unsigned char *input,
    size_t length, fat32_source feed, void *context, uint32_t *start, uint32_t *allocated)
{
    uint32_t previous = 0, source = old->cluster, at = 0;
    struct fat_batch fb = {0};
    enum fs_result r = FS_OK;
    while (at < size) {
        uint32_t cluster;
        r = batch_allocate(v, &fb, &cluster);
        if (r != FS_OK) { goto fail; }
        if (previous) {
            r = fat_batch_set(v, &fb, previous, cluster);
            if (r != FS_OK) { goto fail; }
        } else {
            *start = cluster;
        }
        ++*allocated;
        previous = cluster;
        for (unsigned s = 0; s < v->spc && at < size; ++s) {
            unsigned char bytes[512] = {0};
            if (at < old->size) {
                if (fb.valid && fb.dirty && fb.fat_sec == source / 128u) {
                    r = fat_batch_flush(v, &fb);
                    if (r != FS_OK) { goto fail; }
                }
                r = sector(v, cluster_lba(v, source) + s, bytes);
                if (r != FS_OK) { goto fail; }
                if (old->size - at < 512) { memset(bytes + (old->size - at), 0, 512 - (old->size - at)); }
            }
            uint32_t end = at + (size - at < 512 ? size - at : 512);
            uint32_t first = at > offset ? at : offset;
            uint32_t last = end < offset + length ? end : offset + (uint32_t)length;
            if (first < last) { memcpy(bytes + (first - at), input + (first - offset), last - first); }
            if (feed) {
                r = feed(context, bytes, end - at);
                if (r != FS_OK) { goto fail; }
            }
            if (end - at < 512) { memset(bytes + (end - at), 0, 512 - (end - at)); }
            r = write_sector(v, cluster_lba(v, cluster) + s, bytes);
            if (r != FS_OK) { goto fail; }
            at = end;
        }
        if (at < old->size && at < size) {
            if (fb.valid && fb.dirty && fb.fat_sec == source / 128u) {
                r = fat_batch_flush(v, &fb);
                if (r != FS_OK) { goto fail; }
            }
            r = next_cluster(v, source, &source);
            if (r != FS_OK) { goto fail; }
        }
    }
    r = fat_batch_flush(v, &fb);
    if (r != FS_OK) { goto fail; }
    return flush(v);
fail:
    if (!v->failed) { (void)fat_batch_flush(v, &fb); }
    return r;
}
static enum fs_result replace_file(
    struct fat32_volume *v, const char *path, uint32_t size, uint32_t offset, const void *bytes, size_t length,
    bool preserve, fat32_source feed, void *context)
{
    enum fs_result r = writable(v);
    if (r != FS_OK) { return r; }
    if (!path || *path != '/' || offset > size || length > size - offset || (length && !bytes)) {
        return FS_BAD_ARGUMENT;
    }
    if (size > (uint64_t)FAT_CLUSTERS_PER_FILE * v->spc * 512) { return FS_FILE_TOO_LARGE; }
    struct fat32_entry old = {0};
    r = fat32_lookup(v, path, &old);
    bool create = r == FS_NOT_FOUND;
    if (!create && r != FS_OK) { return r; }
    if (old.directory) { return FS_IS_DIR; }
    if (old.readonly) { return FS_READ_ONLY; }
    unsigned char raw[32] = {0};
    uint16_t long_chars[FAT32_NAME_MAX];
    unsigned pieces = 0, chars = 0;
    uint32_t count = 0;
    if (create) {
        const char *slash = last_char(path, '/');
        size_t n = (size_t)(slash - path);
        if (n >= RAMFS_PATH_MAX) { return FS_PATH_TOO_LONG; }
        char prefix[RAMFS_PATH_MAX] = "/";
        if (n) {
            memcpy(prefix, path, n);
            prefix[n] = 0;
        }
        struct fat32_entry parent;
        r = fat32_lookup(v, prefix, &parent);
        if (r != FS_OK) { return r; }
        if (!parent.directory) { return FS_NOT_DIR; }
        chars = encode_name(slash + 1, long_chars);
        if (!chars) { return FS_INVALID_PATH; }
        bool long_entry;
        r = make_alias(v, parent.cluster, slash + 1, raw, &long_entry);
        if (r != FS_OK) { return r; }
        pieces = long_entry ? (chars + 12) / 13 : 0;
        old.parent = parent.cluster;
        r = find_slots(v, old.parent, pieces + 1, &old.slot);
        if (r != FS_OK) { return r; }
        raw[11] = 32;
        put16(raw + 16, 33);
        put16(raw + 18, 33);
        put16(raw + 24, 33);
    } else {
        r = checked_chain(v, &old, &count);
        if (r != FS_OK) { return r; }
        unsigned char dir[512];
        r = sector(v, old.lba, dir);
        if (r != FS_OK) { return r; }
        memcpy(raw, dir + old.offset, 32);
        raw[11] |= 32;
    }
    struct fat32_entry empty = {0};
    uint32_t start = 0, allocated = 0;
    r = new_contents(v, preserve ? &old : &empty, size, offset, bytes, length, feed, context, &start, &allocated);
    if (r != FS_OK) {
        if (!v->failed && allocated && free_chain(v, start, allocated) != FS_OK) { v->failed = true; }
        return r;
    }
    put16(raw + 20, (uint16_t)(start >> 16));
    put16(raw + 26, (uint16_t)start);
    put32(raw + 28, size);
    r = install_entry(v, old.parent, old.slot, raw, long_chars, chars, pieces);
    if (r == FS_OK) { r = flush(v); }
    if (r == FS_OK) { r = free_chain(v, old.cluster, count); }
    if (r != FS_OK) { v->failed = true; }
    return r;
}
enum fs_result fat32_replace(
    struct fat32_volume *v, const char *path, uint32_t size, uint32_t offset, const void *bytes, size_t length,
    bool preserve)
{ return replace_file(v, path, size, offset, bytes, length, preserve, NULL, NULL); }

enum fs_result
fat32_replace_from(struct fat32_volume *v, const char *path, uint32_t size, fat32_source feed, void *context)
{
    if (!feed) { return FS_BAD_ARGUMENT; }
    return replace_file(v, path, size, 0, NULL, 0, false, feed, context);
}
enum fs_result fat32_unlink(struct fat32_volume *v, const char *path)
{
    enum fs_result r = writable(v);
    if (r != FS_OK) { return r; }
    struct fat32_entry entry;
    r = fat32_lookup(v, path, &entry);
    if (r != FS_OK) { return r; }
    if (entry.directory) { return FS_IS_DIR; }
    if (entry.readonly) { return FS_READ_ONLY; }
    uint32_t count;
    r = checked_chain(v, &entry, &count);
    if (r != FS_OK) { return r; }
    r = put_slot(v, entry.parent, entry.slot, NULL);
    for (unsigned i = 1; r == FS_OK && i <= entry.long_slots; ++i) {
        r = put_slot(v, entry.parent, entry.slot - i, NULL);
    }
    if (r == FS_OK) { r = flush(v); }
    if (r == FS_OK) { r = free_chain(v, entry.cluster, count); }
    if (r != FS_OK) { v->failed = true; }
    return r;
}
enum fs_result fat32_mkdir(struct fat32_volume *v, const char *path)
{
    enum fs_result r = writable(v);
    if (r != FS_OK) { return r; }
    if (!path || *path != '/') { return FS_BAD_ARGUMENT; }
    struct fat32_entry old = {0};
    r = fat32_lookup(v, path, &old);
    if (r == FS_OK) { return FS_EXISTS; }
    if (r != FS_NOT_FOUND) { return r; }
    const char *slash = last_char(path, '/');
    size_t n = (size_t)(slash - path);
    if (!slash[1] || n >= RAMFS_PATH_MAX) { return FS_INVALID_PATH; }
    char prefix[RAMFS_PATH_MAX] = "/";
    if (n) {
        memcpy(prefix, path, n);
        prefix[n] = 0;
    }
    struct fat32_entry parent;
    r = fat32_lookup(v, prefix, &parent);
    if (r != FS_OK) { return r; }
    if (!parent.directory) { return FS_NOT_DIR; }
    uint16_t long_chars[FAT32_NAME_MAX];
    unsigned chars = encode_name(slash + 1, long_chars);
    if (!chars) { return FS_INVALID_PATH; }
    unsigned char raw[32] = {0};
    bool long_entry = false;
    r = make_alias(v, parent.cluster, slash + 1, raw, &long_entry);
    if (r != FS_OK) { return r; }
    unsigned pieces = long_entry ? (chars + 12) / 13 : 0;
    uint32_t slot = 0, dir_cluster = 0;
    r = find_slots(v, parent.cluster, pieces + 1, &slot);
    if (r != FS_OK) { return r; }
    r = allocate_cluster(v, &dir_cluster);
    if (r != FS_OK) { return r; }
    unsigned char dot_sector[512] = {0};
    memcpy(dot_sector, ".          ", 11);
    dot_sector[11] = 0x10;
    put16(dot_sector + 16, 33);
    put16(dot_sector + 18, 33);
    put16(dot_sector + 24, 33);
    put16(dot_sector + 20, (uint16_t)(dir_cluster >> 16));
    put16(dot_sector + 26, (uint16_t)dir_cluster);
    uint32_t up = parent.cluster == v->root ? 0 : parent.cluster;
    memcpy(dot_sector + 32, "..         ", 11);
    dot_sector[43] = 0x10;
    put16(dot_sector + 48, 33);
    put16(dot_sector + 50, 33);
    put16(dot_sector + 56, 33);
    put16(dot_sector + 52, (uint16_t)(up >> 16));
    put16(dot_sector + 58, (uint16_t)up);
    r = write_sector(v, cluster_lba(v, dir_cluster), dot_sector);
    for (unsigned s = 1; r == FS_OK && s < v->spc; ++s) {
        unsigned char zero[512] = {0};
        r = write_sector(v, cluster_lba(v, dir_cluster) + s, zero);
    }
    if (r == FS_OK) { r = flush(v); }
    if (r != FS_OK) {
        if (!v->failed && free_chain(v, dir_cluster, 1) != FS_OK) { v->failed = true; }
        return r;
    }
    raw[11] = 0x10;
    put16(raw + 16, 33);
    put16(raw + 18, 33);
    put16(raw + 24, 33);
    put16(raw + 20, (uint16_t)(dir_cluster >> 16));
    put16(raw + 26, (uint16_t)dir_cluster);
    r = install_entry(v, parent.cluster, slot, raw, long_chars, chars, pieces);
    if (r == FS_OK) { r = flush(v); }
    if (r != FS_OK) { v->failed = true; }
    return r;
}
enum fs_result fat32_format(const struct block_device *device, uint32_t start, uint32_t total, const char label[11])
{
    if (!device || !device->capacity_known || !device->write || !device->flush || !label || !start || total < 66688 ||
        (uint64_t)start + total > device->sectors || (uint64_t)start + total > UINT32_MAX) {
        return FS_BAD_ARGUMENT;
    }
    uint32_t reserved = 32, fats = 2;
    uint32_t fat_sectors = (total - reserved) / 129u;
    uint32_t min_fat = ((total + 2u) * 4u + 511u) / 512u;
    if (fat_sectors < min_fat) { fat_sectors = min_fat; }
    uint32_t overhead = reserved + fats * fat_sectors;
    if (overhead >= total) { return FS_NO_SPACE; }
    uint32_t clusters = total - overhead;
    if (clusters < 65525 || clusters > 0x0fffffed || (uint64_t)(clusters + 2) * 4 > (uint64_t)fat_sectors * 512) {
        return FS_NO_SPACE;
    }
    unsigned char sector_bytes[512] = {0};
    for (uint32_t i = 0; i <= overhead; ++i) {
        if (block_write(device, (uint64_t)start + i, sector_bytes) != BLOCK_OK) { return FS_IO; }
    }
    unsigned char bpb[512] = {0};
    bpb[0] = 0xeb;
    bpb[1] = 0x58;
    bpb[2] = 0x90;
    memcpy(bpb + 3, "OUROS   ", 8);
    put16(bpb + 11, 512);
    bpb[13] = 1;
    put16(bpb + 14, (uint16_t)reserved);
    bpb[16] = (unsigned char)fats;
    bpb[21] = 0xf8;
    put16(bpb + 24, 63);
    put16(bpb + 26, 255);
    put32(bpb + 28, start);
    put32(bpb + 32, total);
    put32(bpb + 36, fat_sectors);
    put32(bpb + 44, 2);
    put16(bpb + 48, 1);
    put16(bpb + 50, 6);
    bpb[64] = 0x80;
    bpb[66] = 0x29;
    put32(bpb + 67, 0x4f555237u);
    memcpy(bpb + 71, label, 11);
    memcpy(bpb + 82, "FAT32   ", 8);
    bpb[90] = 0xeb;
    bpb[91] = 0xfe;
    bpb[510] = 0x55;
    bpb[511] = 0xaa;
    if (block_write(device, start, bpb) != BLOCK_OK || block_write(device, (uint64_t)start + 6, bpb) != BLOCK_OK) {
        return FS_IO;
    }
    unsigned char fsinfo[512] = {0};
    put32(fsinfo, 0x41615252u);
    put32(fsinfo + 484, 0x61417272u);
    put32(fsinfo + 488, clusters - 1);
    put32(fsinfo + 492, 3);
    put32(fsinfo + 508, 0xaa550000u);
    if (block_write(device, (uint64_t)start + 1, fsinfo) != BLOCK_OK ||
        block_write(device, (uint64_t)start + 7, fsinfo) != BLOCK_OK) {
        return FS_IO;
    }
    unsigned char fat0[512] = {0};
    put32(fat0, 0x0ffffff8u);
    put32(fat0 + 4, 0x0fffffffu);
    put32(fat0 + 8, 0x0fffffffu);
    if (block_write(device, (uint64_t)start + reserved, fat0) != BLOCK_OK ||
        block_write(device, (uint64_t)start + reserved + fat_sectors, fat0) != BLOCK_OK) {
        return FS_IO;
    }
    unsigned char root[512] = {0};
    memcpy(root, label, 11);
    root[11] = 0x08;
    if (block_write(device, (uint64_t)start + overhead, root) != BLOCK_OK || block_flush(device) != BLOCK_OK) {
        return FS_IO;
    }
    return FS_OK;
}
