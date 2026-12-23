#ifndef OUROS_IO_LOCK_ORDER_H
#define OUROS_IO_LOCK_ORDER_H

#include <stdbool.h>

/* Worker paths may hold a cursor while entering the RAMFS namespace.
 * Socket queues are terminal and independent of the VFS lock chain. */
enum io_lock_rank { IO_UNLOCKED, IO_CURSOR, IO_NAMESPACE, IO_SOCKET };

static inline bool io_lock_enter(enum io_lock_rank *current, enum io_lock_rank rank, enum io_lock_rank *previous)
{
    if (rank <= *current || (rank == IO_SOCKET && *current != IO_UNLOCKED)) { return false; }
    *previous = *current;
    *current = rank;
    return true;
}

static inline bool io_lock_leave(enum io_lock_rank *current, enum io_lock_rank rank, enum io_lock_rank previous)
{
    if (*current != rank || previous >= rank) { return false; }
    *current = previous;
    return true;
}
#endif
