#include "deadline_queue.h"

static bool earlier(const struct deadline_entry *a,const struct deadline_entry *b)
{ return a->at<b->at || (a->at==b->at && a->order<b->order); }

static void place(struct deadline_queue *q,unsigned at,struct deadline_entry *entry)
{
    q->items[at]=entry;
    entry->position=at;
}

static void sift_up(struct deadline_queue *q,unsigned at,struct deadline_entry *entry)
{
    while (at && earlier(entry,q->items[(at-1)/2])) {
        unsigned parent=(at-1)/2;
        place(q,at,q->items[parent]);
        at=parent;
    }
    place(q,at,entry);
}

bool deadline_insert(struct deadline_queue *q,struct deadline_entry *entry,uint64_t at,uint64_t order)
{
    if (entry->queue || q->count==q->capacity) { return false; }
    *entry=(struct deadline_entry){.at=at,.order=order,.queue=q};
    sift_up(q,q->count++,entry);
    return true;
}

void deadline_remove(struct deadline_entry *entry)
{
    struct deadline_queue *q=entry->queue;
    if (!q) { return; }
    unsigned at=entry->position;
    struct deadline_entry *last=q->items[--q->count];
    q->items[q->count]=NULL;
    *entry=(struct deadline_entry){0};
    if (at==q->count) { return; }
    if (at && earlier(last,q->items[(at-1)/2])) { sift_up(q,at,last);return; }

    while (at<q->count/2) {
        unsigned child=at*2+1;
        if (child+1<q->count && earlier(q->items[child+1],q->items[child])) { ++child; }
        if (!earlier(q->items[child],last)) { break; }
        place(q,at,q->items[child]);
        at=child;
    }
    place(q,at,last);
}
