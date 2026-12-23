#include "futex_queue.h"

static unsigned bucket(struct shared_word word)
{
    uintptr_t object = (uintptr_t)word.object;
    return (unsigned)((object >> 4) ^ (object >> 12) ^ (word.offset >> 2) ^ (word.offset >> 10)) & (FUTEX_BUCKETS - 1);
}

void futex_enqueue(struct futex_queue *queue, struct futex_link *link, struct shared_word word)
{
    if (link->word.object || !word.object) { return; }
    unsigned index = bucket(word);
    struct futex_link *last = queue->buckets[index].last;
    *link = (struct futex_link){.word = word, .previous = last, .owner = queue};
    if (last) {
        last->next = link;
    } else {
        queue->buckets[index].first = link;
    }
    queue->buckets[index].last = link;
}

void futex_remove(struct futex_queue *queue, struct futex_link *link)
{
    if (link->owner != queue) { return; }
    unsigned index = bucket(link->word);
    if (link->previous) {
        link->previous->next = link->next;
    } else {
        queue->buckets[index].first = link->next;
    }
    if (link->next) {
        link->next->previous = link->previous;
    } else {
        queue->buckets[index].last = link->previous;
    }
    *link = (struct futex_link){0};
}

static struct futex_link *same_word(struct futex_link *link, struct shared_word word)
{
    while (link && (link->word.object != word.object || link->word.offset != word.offset)) { link = link->next; }
    return link;
}

struct futex_link *futex_first(struct futex_queue *queue, struct shared_word word)
{ return same_word(queue->buckets[bucket(word)].first, word); }

struct futex_link *futex_next(const struct futex_link *link, struct shared_word word)
{ return same_word(link->next, word); }
