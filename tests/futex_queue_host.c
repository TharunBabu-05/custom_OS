#include "host_assert.h"
#include "futex_queue.h"
#include <stdio.h>

int main(void)
{
    struct futex_queue queue = {0}, second = {0};
    struct futex_link links[128] = {0};
    int object = 0, other = 0;
    const struct shared_word first = {&object, 0};
    const struct shared_word collision = {&object, 1ULL << 30};
    const struct shared_word separate = {&other, 0};
    for (unsigned i = 0; i < 128; ++i) { futex_enqueue(&queue, &links[i], i % 2 ? collision : first); }
    assert(!futex_first(&queue, separate));
    futex_enqueue(&queue, &links[0], separate);
    futex_remove(&second, &links[0]);
    futex_enqueue(&second, &links[0], separate);
    assert(futex_first(&queue, first) == &links[0] && !futex_first(&second, separate));
    for (unsigned i = 0; i < 128; i += 2) {
        struct futex_link *link = futex_first(&queue, first);
        assert(link == &links[i]);
        assert(futex_next(link, first) == (i < 126 ? &links[i + 2] : NULL));
        futex_remove(&queue, link);
    }
    assert(!futex_first(&queue, first) && futex_first(&queue, collision) == &links[1]);
    futex_remove(&queue, &links[63]);
    futex_remove(&queue, &links[127]);
    futex_remove(&queue, &links[127]);
    futex_enqueue(&queue, &links[63], separate);
    assert(futex_first(&queue, separate) == &links[63]);
    for (unsigned i = 0; i < 128; ++i) { futex_remove(&queue, &links[i]); }
    assert(!futex_first(&queue, collision) && !futex_first(&queue, separate));
    futex_enqueue(&second, &links[0], first);
    futex_remove(&queue, &links[0]);
    assert(futex_first(&second, first) == &links[0]);
    futex_remove(&second, &links[0]);
    assert(!links[0].owner && !futex_first(&second, first));
    puts("PASS: futex FIFO matching, collisions, cancellation and waiter reuse.");
    return 0;
}
