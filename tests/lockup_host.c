/* Host tests for the lockup detector's policy (task 585). */
#include "host_assert.h"
#include "lockup.h"
#include <stdio.h>

enum { HZ = 1000, LIMIT = 2 * HZ, GAP = 1500 };

static enum lockup_verdict at(struct lockup_watch *w, uint64_t value, uint64_t now, uint64_t *stuck)
{ return lockup_observe(w, value, now, LIMIT, GAP, stuck); }

int main(void)
{
    struct lockup_watch w = {0};
    uint64_t stuck = 99;
    /* The first observation only starts the evidence. */
    assert(at(&w, 7, 100, &stuck) == LOCKUP_NONE && stuck == 0 && w.started && !w.reported);
    /* A counter that keeps moving is never stuck. */
    for (uint64_t t = 200, v = 8; t < 20000; t += 100, ++v) { assert(at(&w, v, t, &stuck) == LOCKUP_NONE); }
    /* Unchanged for less than the limit: nothing yet. */
    uint64_t since = 19900;
    for (uint64_t t = since + 100; t < since + LIMIT; t += 100) { assert(at(&w, 205, t, &stuck) == LOCKUP_NONE); }
    /* Unchanged for the limit: stuck once, with how long. */
    assert(at(&w, 205, since + LIMIT, &stuck) == LOCKUP_STUCK && stuck == LIMIT && w.reported);
    /* Reported only once while it stays stuck. */
    for (uint64_t t = since + LIMIT + 100; t < since + 10 * HZ; t += 100) {
        assert(at(&w, 205, t, &stuck) == LOCKUP_NONE && w.reported);
    }
    /* Movement after a report is a recovery, with the stuck time. */
    assert(at(&w, 206, since + 10 * HZ, &stuck) == LOCKUP_RECOVERED && stuck == 10 * HZ && !w.reported);
    assert(at(&w, 206, since + 10 * HZ + 100, &stuck) == LOCKUP_NONE && stuck == 0);

    /* The observer itself stalled (a gap longer than GAP between its own
     * checks): the evidence restarts instead of blaming the watched CPU. */
    struct lockup_watch g = {0};
    assert(at(&g, 1, 1000, &stuck) == LOCKUP_NONE);
    assert(at(&g, 1, 1000 + GAP + 1, &stuck) == LOCKUP_NONE && g.since == 1000 + GAP + 1);
    assert(at(&g, 1, 1000 + GAP + 1 + LIMIT / 2, &stuck) == LOCKUP_NONE);
    assert(at(&g, 1, 1000 + GAP + 1 + LIMIT - 1, &stuck) == LOCKUP_NONE);
    assert(at(&g, 1, 1000 + GAP + 1 + LIMIT, &stuck) == LOCKUP_STUCK && stuck == LIMIT);
    /* A stall after a report keeps the report and its start time. */
    uint64_t now = 1000 + GAP + 1 + LIMIT;
    assert(at(&g, 1, now + 5000, &stuck) == LOCKUP_NONE && g.reported);
    assert(at(&g, 2, now + 5100, &stuck) == LOCKUP_RECOVERED && stuck == LIMIT + 5100);

    /* Time that goes backwards (a reset observer) restarts quietly. */
    struct lockup_watch b = {0};
    assert(at(&b, 3, 5000, &stuck) == LOCKUP_NONE);
    assert(at(&b, 3, 4000, &stuck) == LOCKUP_NONE && b.since == 4000 && !b.reported);

    /* Reset forgets everything, including a report. */
    lockup_watch_reset(&w);
    assert(!w.started && !w.reported);
    assert(at(&w, 206, 100, &stuck) == LOCKUP_NONE);

    /* A counter that wraps still counts as movement. */
    struct lockup_watch r = {0};
    assert(at(&r, UINT64_MAX, 10, &stuck) == LOCKUP_NONE);
    assert(at(&r, 0, 20, &stuck) == LOCKUP_NONE && r.since == 20);

    /* A null stuck pointer is allowed. */
    assert(lockup_observe(&r, 0, 20 + LIMIT / 2, LIMIT, GAP, NULL) == LOCKUP_NONE);
    assert(lockup_observe(&r, 0, 20 + LIMIT, LIMIT, GAP, NULL) == LOCKUP_STUCK);
    assert(lockup_observe(&r, 1, 30 + LIMIT, LIMIT, GAP, NULL) == LOCKUP_RECOVERED);
    puts(
        "PASS: lockup policy: stuck once after the limit, recovery with the stuck time, observer stalls restart "
        "the evidence.");
    return 0;
}
