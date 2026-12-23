#ifndef OUROS_RECORD_LOCKS_H
#define OUROS_RECORD_LOCKS_H

#include "user_abi.h"
#include <stdbool.h>

/* Serialized by the caller. Inode IDs belong to one mounted volume. */
enum { RECORD_LOCK_LIMIT = 32 };
struct record_range {
    uintptr_t owner;
    uint64_t first, end;
    unsigned inode, mode;
};
struct record_locks {
    struct record_range ranges[RECORD_LOCK_LIMIT];
};

static inline void record_release(struct record_locks *locks, uintptr_t owner, unsigned inode)
{
    for (unsigned i = 0; i < RECORD_LOCK_LIMIT; ++i) {
        struct record_range *range = &locks->ranges[i];
        if (range->owner == owner && (!inode || range->inode == inode)) { range->owner = 0; }
    }
}

static inline int64_t
record_apply(struct record_locks *locks, uintptr_t owner, unsigned inode, const struct uos_file_lock *request)
{
    if (!inode) { return UOS_EBADF; }
    if (request->mode > UOS_LOCK_EXCLUSIVE || request->first == UINT64_MAX ||
        request->length > UINT64_MAX - request->first || request->timeout_ms > UOS_WAIT_MAX_MS) {
        return UOS_ERROR;
    }
    uint64_t end = request->length ? request->first + request->length : UINT64_MAX;
    struct record_locks edited = {0};
    unsigned count = 0;
    for (unsigned i = 0; i < RECORD_LOCK_LIMIT; ++i) {
        struct record_range range = locks->ranges[i];
        if (!range.owner) { continue; }
        bool overlap = range.inode == inode && range.first < end && request->first < range.end;
        if (overlap && range.owner != owner && request->mode && ((range.mode | request->mode) & UOS_LOCK_EXCLUSIVE)) {
            return UOS_EAGAIN;
        }
        if (!overlap || range.owner != owner) {
            if (count == RECORD_LOCK_LIMIT) { return UOS_ENOSPC; }
            edited.ranges[count++] = range;
            continue;
        }
        if (range.first < request->first) {
            if (count == RECORD_LOCK_LIMIT) { return UOS_ENOSPC; }
            edited.ranges[count] = range;
            edited.ranges[count++].end = request->first;
        }
        if (range.end > end) {
            if (count == RECORD_LOCK_LIMIT) { return UOS_ENOSPC; }
            edited.ranges[count] = range;
            edited.ranges[count++].first = end;
        }
    }
    if (request->mode) {
        if (count == RECORD_LOCK_LIMIT) { return UOS_ENOSPC; }
        edited.ranges[count] = (struct record_range){owner, request->first, end, inode, request->mode};
    }
    *locks = edited;
    return 0;
}
#endif
