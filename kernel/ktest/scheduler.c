/* Scheduler data structure cases for the in-kernel test runner. Each case
 * uses private queue instances, never the live run queues. */
#include "deadline_queue.h"
#include "edf.h"
#include "ktest.h"
#include "run_queue.h"

static void deadline_order(struct ktest *t)
{
    struct deadline_queue q = {.capacity = 4};
    struct deadline_entry e[5] = {0};
    KTEST_CHECK(t, deadline_insert(&q, &e[0], 30, 0));
    KTEST_CHECK(t, deadline_insert(&q, &e[1], 10, 1));
    KTEST_CHECK(t, deadline_insert(&q, &e[2], 20, 0));
    KTEST_CHECK(t, deadline_insert(&q, &e[3], 10, 0));
    KTEST_CHECK(t, !deadline_insert(&q, &e[4], 5, 0)); /* full */
    KTEST_CHECK(t, !deadline_insert(&q, &e[0], 1, 0)); /* already queued */
    KTEST_CHECK(t, q.count == 4 && deadline_first(&q) == &e[3]);
    const struct deadline_entry *expected[] = {&e[3], &e[1], &e[2], &e[0]};
    const struct deadline_entry *at = q.first;
    for (unsigned i = 0; i < 4; ++i, at = at ? at->next : 0) { KTEST_CHECK(t, at == expected[i]); }
    KTEST_CHECK(t, !at && q.last == &e[0]);
    deadline_remove(&e[1]);
    KTEST_CHECK(t, q.count == 3 && e[3].next == &e[2] && e[2].previous == &e[3] && !e[1].queue);
    deadline_remove(&e[1]); /* not queued: no effect */
    KTEST_CHECK(t, q.count == 3);
    deadline_remove(&e[3]);
    deadline_remove(&e[0]);
    deadline_remove(&e[2]);
    KTEST_CHECK(t, !q.count && !q.first && !q.last);
}

static void run_queue_steal(struct ktest *t)
{
    struct run_queue q = {.online = 0x3};
    struct run_link a = {0}, b = {0}, c = {0};
    run_queue_push(&q, &a, 5, 0);
    run_queue_push(&q, &b, 6, 0);
    run_queue_push_policy(&q, &c, 7, 0, 0x1, 0, false, 0); /* CPU 0 only */
    KTEST_CHECK(t, q.ready == 3);
    unsigned slots[RUN_QUEUE_CPUS] = {0}, stolen = 0;
    unsigned assigned = run_queue_select(&q, slots, &stolen);
    KTEST_CHECK(t, assigned == 0x3);
    KTEST_CHECK(t, slots[0] == 5 && slots[1] == 6 && stolen == 1);
    assigned = run_queue_select(&q, slots, &stolen);
    KTEST_CHECK(t, assigned == 0x1 && slots[0] == 7 && !stolen);
    KTEST_CHECK(t, !q.ready && !a.queued && !b.queued && !c.queued);
    KTEST_CHECK(t, !run_queue_select(&q, slots, &stolen));
}

static void edf_admission(struct ktest *t)
{
    struct edf_task task;
    uint64_t hz = 1000000;
    KTEST_CHECK(t, edf_prepare(&task, 0, hz, 2000, 10000, 10000));
    KTEST_CHECK(t, task.runtime == 2000 && task.deadline == 10000 && task.release == 10000);
    KTEST_CHECK(t, !edf_prepare(&task, 0, hz, 0, 10000, 10000)); /* no runtime */
    KTEST_CHECK(t, !edf_prepare(&task, 0, hz, 20000, 10000, 10000)); /* runtime over deadline */
    KTEST_CHECK(t, !edf_prepare(&task, 0, hz, 1000, 10000, 5000)); /* deadline over period */
    KTEST_CHECK(t, !edf_prepare(&task, 0, 1000, 1000, 10000, 10000)); /* coarse clock */
    KTEST_CHECK(t, edf_prepare(&task, 0, hz, 2000, 10000, 10000));
    edf_charge(&task, 1500);
    KTEST_CHECK(t, task.remaining == 500 && !task.throttles);
    edf_charge(&task, 900);
    KTEST_CHECK(t, !task.remaining && task.throttles == 1);
    edf_refresh(&task, 10000, true); /* the next period replenishes */
    KTEST_CHECK(t, task.remaining == 2000 && task.deadline == 20000 && task.releases == 2);
}

static const struct ktest_case cases[] = {
    {"deadline-order", deadline_order}, {"run-queue-steal", run_queue_steal}, {"edf-admission", edf_admission}};

KTEST_SUITE(ktest_scheduler_suite, "scheduler", cases);
