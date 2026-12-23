#include "partition.h"
#include <string.h>

enum { GPT_LIMIT = 128, GPT_ENTRY_BYTES = 128, GPT_HEADER_BYTES = 92 };
struct table {
    struct disk_partition entry[GPT_LIMIT];
    unsigned count;
};

static uint32_t word(const unsigned char *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t quad(const unsigned char *p) { return word(p) | (uint64_t)word(p + 4) << 32; }
static bool equal(const unsigned char *a, const unsigned char *b, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}
static bool empty(const unsigned char *p, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (p[i]) { return false; }
    }
    return true;
}
static uint32_t crc(uint32_t state, const unsigned char *p, size_t bytes)
{
    while (bytes--) {
        state ^= *p++;
        for (unsigned bit = 0; bit < 8; ++bit) { state = (state >> 1) ^ (0xedb88320u & -(state & 1)); }
    }
    return state;
}

static bool append(struct table *t, const struct disk_partition *part)
{
    for (unsigned i = 0; i < t->count; ++i) {
        const struct disk_partition *other = &t->entry[i];
        if ((part->first < other->first + other->sectors && other->first < part->first + part->sectors) ||
            equal(part->id.bytes, other->id.bytes, 16)) {
            return false;
        }
    }
    t->entry[t->count++] = *part;
    return true;
}

static enum partition_result gpt(const struct block_device *disk, uint64_t header, struct table *t)
{
    unsigned char b[512];
    if (block_read(disk, header, b) != BLOCK_OK) { return PARTITION_IO; }
    uint32_t length = word(b + 12), checksum = word(b + 16);
    uint64_t alternate = header == 1 ? disk->sectors - 1 : 1;
    if (!equal(b, (const unsigned char *)"EFI PART", 8) || word(b + 8) != 0x10000 || length < GPT_HEADER_BYTES ||
        length > sizeof(b) || word(b + 20) || quad(b + 24) != header || quad(b + 32) != alternate ||
        empty(b + 56, 16)) {
        return PARTITION_INVALID;
    }
    memset(b + 16, 0, 4);
    if (~crc(UINT32_MAX, b, length) != checksum) { return PARTITION_INVALID; }

    uint64_t first = quad(b + 40), last = quad(b + 48), entries = quad(b + 72);
    unsigned count = word(b + 80), stride = word(b + 84);
    uint32_t expected = word(b + 88), state = UINT32_MAX;
    if (!count || count > GPT_LIMIT || stride != GPT_ENTRY_BYTES) { return PARTITION_INVALID; }
    unsigned sectors = (count + 3) / 4;
    if (first < 2 + sectors || first > last || last >= disk->sectors - 1 - sectors ||
        (header == 1 ? (entries < 2 || entries > first - sectors) : (entries <= last || entries > header - sectors))) {
        return PARTITION_INVALID;
    }
    t->count = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!(i & 3) && block_read(disk, entries + i / 4, b) != BLOCK_OK) { return PARTITION_IO; }
        const unsigned char *p = b + stride * (i & 3);
        state = crc(state, p, stride);
        if (empty(p, 16)) { continue; }
        uint64_t start = quad(p + 32), end = quad(p + 40);
        if (empty(p + 16, 16) || start < first || end > last || end < start) { return PARTITION_INVALID; }
        struct disk_partition part = {
            .id = {.scheme = PARTITION_GPT}, .first = start, .sectors = end - start + 1, .number = i + 1};
        memcpy(part.id.bytes, p + 16, 16);
        memcpy(part.type, p, 16);
        if (!append(t, &part)) { return PARTITION_INVALID; }
    }
    return ~state == expected ? PARTITION_OK : PARTITION_INVALID;
}

enum partition_result partition_scan(const struct block_device *disk, partition_visit visit, void *context)
{
    if (!disk || !disk->capacity_known || !disk->read || !visit || disk->sectors < 2) { return PARTITION_INVALID; }
    unsigned char b[512];
    if (block_read(disk, 0, b) != BLOCK_OK) { return PARTITION_IO; }
    if (b[510] != 0x55 || b[511] != 0xaa) { return PARTITION_INVALID; }
    struct table t = {.count = 0};
    const unsigned char *entries = b + 446;
    unsigned protective = 0, used = 0;
    for (unsigned i = 0; i < 4; ++i) {
        used += entries[16 * i + 4] != 0;
        if (entries[16 * i + 4] == 0xee) {
            if (word(entries + 16 * i + 8) != 1 || !word(entries + 16 * i + 12)) { return PARTITION_INVALID; }
            ++protective;
        }
    }
    if (protective) {
        if (protective != 1 || used != 1 || disk->sectors < 8) { return PARTITION_INVALID; }
        enum partition_result result = gpt(disk, 1, &t);
        if (result != PARTITION_OK) {
            result = gpt(disk, disk->sectors - 1, &t);
            if (result != PARTITION_OK) { return result; }
        }
    } else {
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned char *p = entries + 16 * i;
            if (!p[4]) { continue; }
            struct disk_partition part = {
                .id = {.scheme = PARTITION_MBR},
                .first = word(p + 8),
                .sectors = word(p + 12),
                .number = i + 1,
                .type = {p[4]}};
            if (!part.first || !part.sectors || part.first >= disk->sectors ||
                part.sectors > disk->sectors - part.first) {
                return PARTITION_INVALID;
            }
            memcpy(part.id.bytes, b + 440, 4);
            part.id.bytes[4] = (unsigned char)part.number;
            if (!append(&t, &part)) { return PARTITION_INVALID; }
        }
    }
    for (unsigned i = 0; i < t.count; ++i) { visit(&t.entry[i], context); }
    return PARTITION_OK;
}

struct pick {
    const struct partition_id *id;
    struct disk_partition part;
    unsigned count;
};
static void match(const struct disk_partition *part, void *arg)
{
    struct pick *pick = arg;
    if (part->id.scheme == pick->id->scheme && equal(part->id.bytes, pick->id->bytes, 16)) {
        ++pick->count;
        pick->part = *part;
    }
}

enum partition_result partition_find(
    const struct block_device *const *devices, size_t count, const struct partition_id *id, size_t *device_index,
    struct disk_partition *out)
{
    if (!devices || !count || !id || !device_index || !out ||
        (id->scheme != PARTITION_GPT && id->scheme != PARTITION_MBR) ||
        (id->scheme == PARTITION_MBR && empty(id->bytes, 4))) {
        return PARTITION_INVALID;
    }
    struct pick pick = {.id = id};
    size_t found = 0;
    for (size_t i = 0; i < count; ++i) {
        unsigned prior = pick.count;
        enum partition_result r = partition_scan(devices[i], match, &pick);
        if (r != PARTITION_OK) { return r; }
        if (pick.count > 1) { return PARTITION_AMBIGUOUS; }
        if (pick.count != prior) { found = i; }
    }
    if (!pick.count) { return PARTITION_MISSING; }
    *device_index = found;
    *out = pick.part;
    return PARTITION_OK;
}

static unsigned hex(unsigned c)
{ return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 16; }

bool partition_parse_id(const char *text, struct partition_id *out)
{
    if (!text || !out) { return false; }
    unsigned count = 0;
    while (count <= 36 && text[count]) { ++count; }
    struct partition_id id = {.scheme = count == 11 ? PARTITION_MBR : PARTITION_GPT};
    const unsigned char order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    if (count != 11 && count != 36) { return false; }
    unsigned digits = count == 11 ? 5 : 16, at = 0;
    for (unsigned i = 0; i < digits; ++i) {
        if ((i == 4 || (count == 36 && (i == 6 || i == 8 || i == 10))) && text[at++] != '-') { return false; }
        unsigned a = hex((unsigned char)text[at++]), b = hex((unsigned char)text[at++]);
        if (a > 15 || b > 15) { return false; }
        id.bytes[count == 11 && i == 4 ? 4 : order[i]] = (unsigned char)(a * 16 + b);
    }
    if (count == 11 && (empty(id.bytes, 4) || id.bytes[4] < 1 || id.bytes[4] > 4)) { return false; }
    *out = id;
    return true;
}
