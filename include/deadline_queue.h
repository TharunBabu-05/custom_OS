#ifndef OS_DEADLINE_QUEUE_H
#define OS_DEADLINE_QUEUE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct deadline_entry {
    uint64_t at, order;
    struct deadline_queue *queue;
    struct deadline_entry *previous, *next;
};
struct deadline_queue {
    struct deadline_entry *first, *last;
    unsigned capacity, count;
};

/* Storage and entries are owned by the caller. A queued entry stays at a
 * stable address until removed. Each queue has one serialized owner. */
bool deadline_insert(struct deadline_queue *, struct deadline_entry *, uint64_t at, uint64_t order);
void deadline_remove(struct deadline_entry *);
static inline struct deadline_entry *deadline_first(const struct deadline_queue *q) { return q->first; }
#endif
