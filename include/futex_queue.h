#ifndef OUROS_FUTEX_QUEUE_H
#define OUROS_FUTEX_QUEUE_H
#include <stdint.h>

struct shared_word {
    const void *object;
    uint64_t offset;
};
struct futex_queue;
struct futex_link {
    struct shared_word word;
    struct futex_link *previous, *next;
    struct futex_queue *owner;
};
enum { FUTEX_BUCKETS = 64 };
struct futex_queue {
    struct {
        struct futex_link *first, *last;
    } buckets[FUTEX_BUCKETS];
};

/* The boot CPU serializes all operations. Each link may be queued on at
 * most one word, and removal must name the queue that owns the link. */
void futex_enqueue(struct futex_queue *, struct futex_link *, struct shared_word);
void futex_remove(struct futex_queue *, struct futex_link *);
struct futex_link *futex_first(struct futex_queue *, struct shared_word);
struct futex_link *futex_next(const struct futex_link *, struct shared_word);
#endif
