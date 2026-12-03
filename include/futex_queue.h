#ifndef OUROS_FUTEX_QUEUE_H
#define OUROS_FUTEX_QUEUE_H
#include <stdint.h>

struct shared_word { const void *object;uint64_t offset; };
struct futex_link {
    struct shared_word word;
    struct futex_link *previous,*next;
};
enum { FUTEX_BUCKETS=64 };
struct futex_queue {
    struct { struct futex_link *first,*last; } buckets[FUTEX_BUCKETS];
};

/* The boot CPU serializes all operations. Each link has a stable owner
 * and may be queued on at most one word. */
void futex_enqueue(struct futex_queue *,struct futex_link *,struct shared_word);
void futex_remove(struct futex_queue *,struct futex_link *);
struct futex_link *futex_first(struct futex_queue *,struct shared_word);
struct futex_link *futex_next(const struct futex_link *,struct shared_word);
#endif
