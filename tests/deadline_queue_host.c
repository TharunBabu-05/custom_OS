#include "host_assert.h"
#include "deadline_queue.h"
#include <stdio.h>

enum { SLOTS = 32 };

static void check_queue(const struct deadline_queue *queue, const struct deadline_entry *nodes)
{
    const struct deadline_entry *first = NULL;
    unsigned count = 0;
    for (unsigned i = 0; i < SLOTS; ++i) {
        const struct deadline_entry *entry = &nodes[i];
        if (entry->queue != queue) { continue; }
        ++count;
        if (!first || entry->at < first->at || (entry->at == first->at && entry->order < first->order)) {
            first = entry;
        }
    }
    assert(queue->count == count && deadline_first(queue) == first);
    const struct deadline_entry *previous = NULL;
    unsigned linked = 0;
    for (const struct deadline_entry *entry = queue->first; entry; entry = entry->next) {
        assert(entry->queue == queue && entry->previous == previous);
        assert(!previous || previous->at < entry->at || (previous->at == entry->at && previous->order <= entry->order));
        previous = entry;
        ++linked;
    }
    assert(linked == count && previous == queue->last);
}

int main(void)
{
    struct deadline_entry nodes[SLOTS] = {0};
    struct deadline_queue a = {0}, b = {.capacity = 2};
    assert(!deadline_first(&a) && !deadline_first(&b));
    for (unsigned i = SLOTS; i > 0; --i) { assert(deadline_insert(&a, &nodes[i - 1], 100, i)); }
    assert(!deadline_insert(&b, &nodes[0], 1, 0));
    for (unsigned i = 0; i < SLOTS; ++i) {
        assert(deadline_first(&a) == &nodes[i]);
        deadline_remove(&nodes[i]);
        deadline_remove(&nodes[i]);
        assert(!nodes[i].queue && !nodes[i].at);
    }
    assert(deadline_insert(&b, &nodes[0], 0, 0));
    assert(deadline_insert(&b, &nodes[1], UINT64_MAX, 1));
    assert(!deadline_insert(&b, &nodes[2], 1, 2) && !nodes[2].queue);
    assert(deadline_insert(&a, &nodes[2], 25, 2));
    assert(deadline_first(&b) == &nodes[0] && deadline_first(&a) == &nodes[2]);
    deadline_remove(&nodes[0]);
    assert(deadline_first(&b) == &nodes[1] && deadline_first(&a) == &nodes[2]);

    uint32_t random = 123457;
    for (unsigned step = 0; step < 8000; ++step) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        unsigned slot = random % SLOTS;
        deadline_remove(&nodes[slot]);
        if (random & 128) {
            struct deadline_queue *queue = random & 256 ? &a : &b;
            bool room = !queue->capacity || queue->count < queue->capacity;
            assert(deadline_insert(queue, &nodes[slot], (random >> 16) % 64, slot) == room);
        }
        check_queue(&a, nodes);
        check_queue(&b, nodes);
    }
    for (unsigned i = 0; i < SLOTS; ++i) { deadline_remove(&nodes[i]); }
    assert(!deadline_first(&a) && !deadline_first(&b));
    puts("PASS: deadline order, equal-time order, full queues, arbitrary cancellation and independent queue reuse.");
    return 0;
}
