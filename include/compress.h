#ifndef OS_COMPRESS_H
#define OS_COMPRESS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Inputs and outputs must be disjoint. The output size is zero on failure. */
bool gzip_pack(const void *, size_t, void *, size_t, size_t *);
bool gzip_unpack(const void *, size_t, void *, size_t, size_t *);
bool lz4_pack(const void *, size_t, void *, size_t, size_t *);
bool lz4_unpack(const void *, size_t, void *, size_t, size_t *);
bool deflate_unpack(const void *, size_t, void *, size_t, size_t *);
bool zlib_unpack(const void *, size_t, void *, size_t, size_t *);
uint32_t compression_crc32(const void *, size_t);
#endif
