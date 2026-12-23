#include "compress.h"
#include "text_io.h"
#include <string.h>

enum { SOURCE_LIMIT = 1024 * 1024, PACKED_LIMIT = SOURCE_LIMIT + SOURCE_LIMIT / 8 + 64 };
typedef bool (*codec)(const void *, size_t, void *, size_t, size_t *);

static void *buffer(size_t capacity)
{
    int64_t address = uos_mmap(NULL, capacity, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    return address > 0 ? (void *)(uintptr_t)address : NULL;
}
static bool load(const char *path, unsigned char *data, size_t capacity, size_t *bytes)
{
    int64_t fd = file_input_open(path);
    if (fd < 0) { return false; }
    size_t at = 0;
    int64_t got = 0;
    while (at < capacity) {
        size_t count = capacity - at;
        if (count > TEXT_IO_BYTES) { count = TEXT_IO_BYTES; }
        got = file_input_read(fd, data + at, count);
        if (got <= 0) { break; }
        at += (size_t)got;
    }
    if (at == capacity) {
        unsigned char end;
        got = file_input_read(fd, &end, 1);
    }
    *bytes = at;
    return !file_input_finish(fd, got == 0 ? 0 : 1);
}
int app_main(void)
{
    char mode[12], path[256];
    if (uos_argc() != 3 || uos_arg(1, mode, sizeof(mode)) <= 0 || uos_arg(2, path, sizeof(path)) <= 0) { goto usage; }
    bool decode = !strcmp(mode, "gunzip") || !strcmp(mode, "unlz4");
    codec operation = !strcmp(mode, "gzip") ? gzip_pack
        : !strcmp(mode, "gunzip")           ? gzip_unpack
        : !strcmp(mode, "lz4")              ? lz4_pack
        : !strcmp(mode, "unlz4")            ? lz4_unpack
                                            : NULL;
    if (!operation) { goto usage; }
    size_t input_limit = decode ? PACKED_LIMIT : SOURCE_LIMIT, output_limit = decode ? SOURCE_LIMIT : PACKED_LIMIT;
    unsigned char *input = buffer(input_limit), *output = buffer(output_limit);
    size_t bytes, packed;
    bool ok = input && output && load(path, input, input_limit, &bytes) &&
        operation(input, bytes, output, output_limit, &packed) && text_write(output, packed);
    if (output && uos_munmap(output, output_limit)) { ok = false; }
    if (input && uos_munmap(input, input_limit)) { ok = false; }
    return ok ? 0 : 1;
usage:
    uos_puts("Usage: compress gzip|gunzip|lz4|unlz4 FILE|- > OUTPUT\n");
    return 2;
}
