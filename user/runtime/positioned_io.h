#ifndef OUROS_POSITIONED_IO_H
#define OUROS_POSITIONED_IO_H

#include "user.h"

enum { UOS_POSITIONED_IOV_MAX = 64 };
struct uos_io_vector {
    void *base;
    size_t bytes;
};

/* Transfers use bounded scalar calls. After a short transfer or an error
 * following progress, return the number of bytes already transferred. */
static inline int64_t uos_positioned_vectors(
    uint64_t handle, const struct uos_io_vector *vectors, unsigned count, uint64_t offset, bool write)
{
    if (count > UOS_POSITIONED_IOV_MAX || (count && !vectors) || offset > INT64_MAX) { return UOS_ERROR; }
    uint64_t end = offset;
    for (unsigned i = 0; i < count; ++i) {
        if (vectors[i].bytes > (uint64_t)INT64_MAX - end) { return UOS_ERROR; }
        uintptr_t base = (uintptr_t)vectors[i].base;
        if (vectors[i].bytes && (!base || vectors[i].bytes - 1 > UINTPTR_MAX - base)) { return UOS_EFAULT; }
        end += vectors[i].bytes;
    }
    int64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        size_t bytes = vectors[i].bytes;
        unsigned char *base = vectors[i].base;
        while (bytes) {
            size_t chunk = bytes < 512 ? bytes : 512;
            int64_t n = write ? uos_pwrite(handle, base, chunk, offset) : uos_pread(handle, base, chunk, offset);
            if (n < 0) { return total ? total : n; }
            total += n;
            if ((size_t)n != chunk) { return total; }
            base += chunk;
            bytes -= chunk;
            offset += chunk;
        }
    }
    return total;
}

static inline int64_t uos_preadv(uint64_t handle, const struct uos_io_vector *vectors, unsigned count, uint64_t offset)
{ return uos_positioned_vectors(handle, vectors, count, offset, false); }

static inline int64_t uos_pwritev(uint64_t handle, const struct uos_io_vector *vectors, unsigned count, uint64_t offset)
{ return uos_positioned_vectors(handle, vectors, count, offset, true); }

#endif
