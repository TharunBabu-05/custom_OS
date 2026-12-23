#include "native_dev.h"
#include "elf_app.h"

static bool read_bytes(int64_t fd, void *buffer, size_t size)
{
    for (size_t used = 0; used < size;) {
        size_t amount = size - used;
        if (amount > 512) { amount = 512; }
        int64_t actual = uos_read(fd, (unsigned char *)buffer + used, amount);
        if (actual != (int64_t)amount) { return false; }
        used += amount;
    }
    return true;
}

bool dev_read(const char *path, void *buffer, size_t capacity, size_t *size)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    struct uos_file_info info;
    bool ok = uos_fstat(fd, &info) == 0 && info.bytes <= capacity && read_bytes(fd, buffer, (size_t)info.bytes);
    if (uos_close(fd) != 0) { ok = false; }
    if (ok) { *size = (size_t)info.bytes; }
    return ok;
}

char *dev_source(const char *path, size_t limit, size_t *size)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return NULL; }
    struct uos_file_info info;
    char *source = NULL;
    if (!uos_fstat(fd, &info) && info.bytes <= limit && info.bytes < SIZE_MAX) {
        source = malloc((size_t)info.bytes + 1);
    }
    bool ok = source && read_bytes(fd, source, (size_t)info.bytes) && !memchr(source, 0, (size_t)info.bytes);
    if (uos_close(fd) || !ok) {
        free(source);
        return NULL;
    }
    *size = (size_t)info.bytes;
    source[*size] = 0;
    return source;
}

bool dev_args_add(struct app_args *args, const char *word)
{
    size_t n = strlen(word) + 1;
    if (args->count >= APP_ARG_LIMIT || n > APP_ARG_BYTES - args->used) { return false; }
    args->offset[args->count++] = args->used;
    memcpy(args->bytes + args->used, word, n);
    args->used += (unsigned)n;
    return true;
}

bool dev_data_path(const char *path)
{
    if (strncmp(path, "/data/", 6) || !path[6]) { return false; }
    for (const char *part = path + 6; *part;) {
        size_t n = strcspn(part, "/");
        if (!n || (n == 1 && part[0] == '.') || (n == 2 && !strncmp(part, "..", 2))) { return false; }
        part += n;
        if (*part && !*++part) { return false; }
    }
    return true;
}

void dev_le(unsigned char *p, uint64_t value, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) { p[i] = (unsigned char)(value >> (i * 8)); }
}

static size_t page_align(size_t size) { return (size + APP_PAGE_BYTES - 1) & ~(size_t)(APP_PAGE_BYTES - 1); }

uint64_t native_address(const struct native_image *image, unsigned section, size_t offset)
{
    static const unsigned bases[] = {NATIVE_HEADER, 0x8000, 0x10000, 0x10000};
    if (section == NATIVE_BSS) { offset += page_align(image->size[NATIVE_DATA]); }
    return APP_LARGE_BASE + bases[section] + offset;
}

bool native_emit(struct native_image *image, unsigned section, const void *data, size_t size)
{
    size_t *used = &image->size[section];
    size_t limit = section == NATIVE_TEXT ? NATIVE_SECTION_MAX - NATIVE_HEADER : NATIVE_SECTION_MAX;
    if (size > limit - *used || (data && section == NATIVE_BSS)) { return false; }
    if (section != NATIVE_BSS) {
        if (data) {
            memcpy(image->data[section] + *used, data, size);
        } else {
            memset(image->data[section] + *used, 0, size);
        }
    }
    *used += size;
    return true;
}

static void segment(unsigned char *header, uint64_t va, size_t offset, size_t file, size_t mem, unsigned flags)
{
    dev_le(header, 1, 4);
    dev_le(header + 4, flags, 4);
    dev_le(header + 8, offset, 8);
    dev_le(header + 16, va, 8);
    dev_le(header + 24, va, 8);
    dev_le(header + 32, file, 8);
    dev_le(header + 40, mem, 8);
    dev_le(header + 48, APP_PAGE_BYTES, 8);
}

bool native_elf(const struct native_image *image, size_t entry, const char *path)
{
    if (!dev_data_path(path) || entry >= image->size[NATIVE_TEXT] || entry % 4) { return false; }
    size_t rx = NATIVE_HEADER + image->size[NATIVE_TEXT], ro = image->size[NATIVE_RO];
    size_t rw = image->size[NATIVE_DATA], bss = image->size[NATIVE_BSS];
    size_t ro_at = page_align(rx), rw_at = page_align(ro ? ro_at + ro : rx);
    size_t bytes = rw || bss ? rw_at + rw : ro ? ro_at + ro : rx;
    unsigned count = 1 + (ro != 0) + (rw + bss != 0);
    static unsigned char elf[3 * NATIVE_SECTION_MAX];
    memset(elf, 0, bytes);
    memcpy(elf, "\177ELF\2\1\1", 7);
    dev_le(elf + 16, 2, 2);
    dev_le(elf + 18, 183, 2);
    dev_le(elf + 20, 1, 4);
    dev_le(elf + 24, native_address(image, NATIVE_TEXT, entry), 8);
    dev_le(elf + 32, 64, 8);
    dev_le(elf + 52, 64, 2);
    dev_le(elf + 54, 56, 2);
    dev_le(elf + 56, count, 2);
    segment(elf + 64, APP_LARGE_BASE, 0, rx, rx, APP_PF_R | APP_PF_X);
    memcpy(elf + NATIVE_HEADER, image->data[NATIVE_TEXT], image->size[NATIVE_TEXT]);
    if (ro) {
        segment(elf + 120, native_address(image, NATIVE_RO, 0), ro_at, ro, ro, APP_PF_R);
        memcpy(elf + ro_at, image->data[NATIVE_RO], ro);
    }
    if (rw || bss) {
        size_t memory = bss ? page_align(rw) + bss : rw;
        segment(
            elf + 64 + 56 * (count - 1), native_address(image, NATIVE_DATA, 0), rw_at, rw, memory, APP_PF_R | APP_PF_W);
        memcpy(elf + rw_at, image->data[NATIVE_DATA], rw);
    }
    struct app_image_plan plan;
    bool ok = app_elf_plan(elf, bytes, &plan) == APP_ELF_OK && uos_replace(path, elf, bytes) == (int64_t)bytes;
    if (ok) { (void)uos_vfs_control(UOS_VFS_CHMOD, path, 0755, 0); }
    return ok;
}

bool native_relative(int64_t distance, unsigned bits, unsigned shift, uint32_t *field)
{
    int64_t unit = INT64_C(1) << shift;
    int64_t scaled = distance / unit, limit = INT64_C(1) << (bits - 1);
    if (distance % unit || scaled < -limit || scaled >= limit) { return false; }
    *field = (uint32_t)scaled & ((UINT32_C(1) << bits) - 1);
    return true;
}

bool native_insn(struct native_image *image, uint32_t word)
{
    unsigned char bytes[4];
    dev_le(bytes, word, 4);
    return image->size[NATIVE_TEXT] % 4 == 0 && native_emit(image, NATIVE_TEXT, bytes, 4);
}

bool native_mov(struct native_image *image, unsigned reg, bool wide, uint64_t value)
{
    unsigned parts = wide ? 4 : 2;
    uint32_t sf = wide ? 0x80000000U : 0;
    if (!native_insn(image, sf | 0x52800000U | ((uint32_t)value & 65535U) << 5 | reg)) { return false; }
    for (unsigned i = 1; i < parts; ++i) {
        uint32_t part = (uint32_t)(value >> (16 * i)) & 65535U;
        if (part && !native_insn(image, sf | 0x72800000U | i << 21 | part << 5 | reg)) { return false; }
    }
    return true;
}

bool native_debug_map(const struct native_image *image, const uint16_t *lines, const char *path)
{
    if (!dev_data_path(path)) { return false; }
    static unsigned char map[16 + NATIVE_SECTION_MAX / 2];
    size_t count = image->size[NATIVE_TEXT] / 4, bytes = 16 + count * 2;
    memcpy(map, "UOSLINE\1", 8);
    dev_le(map + 8, native_address(image, NATIVE_TEXT, 0), 8);
    for (size_t i = 0; i < count; ++i) { dev_le(map + 16 + i * 2, lines[i], 2); }
    return uos_replace(path, map, bytes) == (int64_t)bytes;
}
