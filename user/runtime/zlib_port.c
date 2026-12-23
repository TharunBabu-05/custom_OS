#include "user.h"

void *ouros_zlib_malloc(size_t bytes);
void *ouros_zlib_calloc(size_t items, size_t bytes);
void ouros_zlib_free(void *pointer);

/* zlib's default stream needs allocations larger than the legacy heap. */
void *ouros_zlib_malloc(size_t bytes)
{
    enum { PAGE = 4096, HEADER = 16 };
    if (bytes > SIZE_MAX - HEADER - (PAGE - 1)) { return NULL; }
    size_t length = (bytes + HEADER + PAGE - 1) & ~(size_t)(PAGE - 1);
    int64_t address = uos_mmap(NULL, length, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (address < 0) { return NULL; }
    size_t *base = (void *)(uintptr_t)address;
    *base = length;
    return (unsigned char *)base + 16;
}

void *ouros_zlib_calloc(size_t items, size_t bytes)
{
    if (items && bytes > SIZE_MAX / items) { return NULL; }
    return ouros_zlib_malloc(items * bytes);
}

void ouros_zlib_free(void *pointer)
{
    if (!pointer) { return; }
    size_t *base = (void *)((unsigned char *)pointer - 16);
    (void)uos_munmap(base, *base);
}
