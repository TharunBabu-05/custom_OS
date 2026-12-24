#ifndef OUROS_FD_TABLE_H
#define OUROS_FD_TABLE_H
#include <stdbool.h>
#include <stdint.h>

/* Numbered descriptor tables (kernel plan task 529). The boot CPU changes a
 * table only between multicore rounds. Inside a round, threads of one
 * process on several CPUs change it under the process's descriptor lock,
 * and a closed entry is only detached: its object is released at the next
 * round boundary. No slice runs across a boundary, so a reader that copied
 * the entry before the close finishes with a live object, and one that
 * copies it after sees an empty slot. tests/concurrency_model_host.c checks
 * these functions against every interleaving of a reader, two closes and a
 * dup. Everything here is portable and arch-free. */
struct fd_reference {
    uint64_t owner, token;
    unsigned kind, refs;
};

struct numbered_fd {
    uint64_t token;
    struct fd_reference *object;
    uint8_t kind, flags;
};

enum { FD_DEFERRED_MAX = 8 };
struct fd_deferred {
    unsigned count;
    struct numbered_fd entries[FD_DEFERRED_MAX];
};

/* Empty a slot. *shared is true when another slot still holds the same
 * uncounted object, so nothing may be released. Counted entries (an
 * fd_reference, or the kind given as counted_kind) hold one reference per
 * slot and are never shared. */
static inline struct numbered_fd
fd_table_detach(struct numbered_fd *table, unsigned slots, unsigned slot, unsigned counted_kind, bool *shared)
{
    struct numbered_fd old = table[slot];
    table[slot] = (struct numbered_fd){0};
    *shared = false;
    if (!old.kind || old.object || old.kind == counted_kind) { return old; }
    for (unsigned i = 0; i < slots; ++i) {
        if (table[i].kind == old.kind && table[i].token == old.token && !table[i].object) {
            *shared = true;
            break;
        }
    }
    return old;
}

static inline bool fd_table_plain(const struct numbered_fd *fd, unsigned plain_kind)
{ return fd->kind == plain_kind && !fd->object; }

/* Close inside a round. Only plain entries of plain_kind are handled; for
 * anything else, or with no room to defer, return false and leave the
 * call to the boot CPU. */
static inline bool fd_table_close_deferred(
    struct numbered_fd *table, unsigned slots, unsigned slot, unsigned plain_kind, struct fd_deferred *deferred)
{
    if (!fd_table_plain(&table[slot], plain_kind) || deferred->count == FD_DEFERRED_MAX) { return false; }
    bool shared;
    struct numbered_fd old = fd_table_detach(table, slots, slot, 0, &shared);
    if (!shared) { deferred->entries[deferred->count++] = old; }
    return true;
}

/* dup2 inside a round from one plain slot to another slot that is empty
 * or plain. The replaced entry is detached like a close. */
static inline bool fd_table_dup_deferred(
    struct numbered_fd *table, unsigned slots, unsigned from, unsigned to, uint8_t flags, uint8_t flag_mask,
    unsigned plain_kind, struct fd_deferred *deferred)
{
    struct numbered_fd fd = table[from];
    if (!fd_table_plain(&fd, plain_kind)) { return false; }
    if (from == to) { return true; }
    if (table[to].kind) {
        if (!fd_table_plain(&table[to], plain_kind) || deferred->count == FD_DEFERRED_MAX) { return false; }
        bool shared;
        struct numbered_fd old = fd_table_detach(table, slots, to, 0, &shared);
        /* The source still holds the same object when both slots shared it. */
        if (!shared && old.token != fd.token) { deferred->entries[deferred->count++] = old; }
    }
    fd.flags = (uint8_t)((fd.flags & ~flag_mask) | flags);
    table[to] = fd;
    return true;
}
#endif
