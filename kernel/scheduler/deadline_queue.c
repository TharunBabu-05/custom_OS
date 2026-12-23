#include "deadline_queue.h"

static bool earlier(const struct deadline_entry *a, const struct deadline_entry *b)
{ return a->at < b->at || (a->at == b->at && a->order < b->order); }

bool deadline_insert(struct deadline_queue *q, struct deadline_entry *entry, uint64_t at, uint64_t order)
{
    if (entry->queue || (q->capacity && q->count >= q->capacity)) { return false; }
    *entry = (struct deadline_entry){.at = at, .order = order, .queue = q};
    struct deadline_entry *previous = q->last;
    while (previous && earlier(entry, previous)) { previous = previous->previous; }
    entry->previous = previous;
    entry->next = previous ? previous->next : q->first;
    if (previous) {
        previous->next = entry;
    } else {
        q->first = entry;
    }
    if (entry->next) {
        entry->next->previous = entry;
    } else {
        q->last = entry;
    }
    ++q->count;
    return true;
}

void deadline_remove(struct deadline_entry *entry)
{
    struct deadline_queue *q = entry->queue;
    if (!q) { return; }
    if (entry->previous) {
        entry->previous->next = entry->next;
    } else {
        q->first = entry->next;
    }
    if (entry->next) {
        entry->next->previous = entry->previous;
    } else {
        q->last = entry->previous;
    }
    --q->count;
    *entry = (struct deadline_entry){0};
}
