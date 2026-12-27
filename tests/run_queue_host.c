#include "host_assert.h"
#include "run_queue.h"
#include "edf.h"
#include <stdio.h>

enum { TEST_SLOTS = 96 };

static void affinity_edf(void)
{
    struct run_queue queue = {.online = 15};
    struct run_link pinned[5] = {0};
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    run_queue_push_policy(&queue, &pinned[0], 0, 0, 4, 0, false, 200);
    run_queue_push_policy(&queue, &pinned[1], 1, 0, 4, 0, false, 120);
    run_queue_push_policy(&queue, &pinned[2], 2, 2, 4, 4, true, 0);
    run_queue_push_policy(&queue, &pinned[3], 3, 2, 4, 0, false, 0);
    assert(run_queue_select(&queue, picks, &stolen) == 4 && !stolen && picks[2] == 1);
    assert(run_queue_select(&queue, picks, &stolen) == 4 && !stolen && picks[2] == 0);
    assert(run_queue_select(&queue, picks, &stolen) == 4 && !stolen && picks[2] == 2);
    assert(run_queue_select(&queue, picks, &stolen) == 4 && !stolen && picks[2] == 3);
    run_queue_push_policy(&queue, &pinned[4], 4, 3, 1, 0, false, 0);
    assert(run_queue_select(&queue, picks, &stolen) == 1 && !stolen && picks[0] == 4);
    run_queue_push_policy(&queue, &pinned[0], 0, 0, 1, 2, true, 0);
    run_queue_push_policy(&queue, &pinned[1], 1, 0, 1, 4, false, 0);
    assert(run_queue_select(&queue, picks, &stolen) == 1 && picks[0] == 1);
    assert(run_queue_select(&queue, picks, &stolen) == 1 && picks[0] == 0);

    struct edf_task task;
    assert(!edf_prepare(&task, 10, 54000000, 900, 1000, 1000));
    assert(!edf_prepare(&task, 10, 54000000, 500, 1000, 999));
    assert(edf_prepare(&task, 10, 54000000, 500, 1000, 2000));
    assert(task.deadline == 54010 && task.release == 108010 && task.density == 500000);
    edf_charge(&task, 26999);
    assert(task.remaining == 1 && !task.throttles);
    edf_charge(&task, 1);
    assert(!task.remaining && task.throttles == 1);
    edf_refresh(&task, 54010, true);
    assert(task.closed && !task.misses);
    edf_refresh(&task, 108009, true);
    assert(task.releases == 1);
    edf_refresh(&task, 108010, true);
    assert(task.releases == 2 && task.remaining == 27000 && !task.closed);
    edf_refresh(&task, 162010, true);
    assert(task.closed && task.misses == 1);
    edf_refresh(&task, 540010, true);
    assert(task.releases == 6 && task.deadline == 594010);
    puts("PASS: CPU masks, pinned EDF order, inherited priority and exact counter-tick replenishment.");
}

static void weighted_balance(void)
{
    struct run_queue q = {.online = 15};
    struct run_link load[4] = {0};
    for (unsigned i = 0; i < 8; ++i) { run_queue_sample(&q, 0, 100, 100); }
    assert(q.cpu[0].load > 150 && !q.cpu[1].load);
    run_queue_push_policy(&q, &load[0], 0, 0, 15, 2, false, 0);
    assert(load[0].cpu == 1 && q.balanced == 1);
    run_queue_push_policy(&q, &load[1], 1, 0, 1, 2, false, 0);
    run_queue_push_policy(&q, &load[2], 2, 0, 15, 2, true, 0);
    run_queue_push_policy(&q, &load[3], 3, 0, 15, 2, false, 400);
    assert(load[1].cpu == 0 && load[2].cpu == 0 && load[3].cpu == 0 && q.balanced == 1);
    for (unsigned i = 0; i < 8; ++i) { run_queue_sample(&q, 0, 0, 100); }
    assert(q.cpu[0].load < 75);
    assert(q.cpu[0].weight == 9 && q.cpu[1].weight == 3);
    for (unsigned i = 0; i < 4; ++i) { run_queue_remove(&q, &load[i]); }
    assert(!q.ready && !q.cpu[0].weight && !q.cpu[1].weight);
    puts("PASS: exponential CPU load moves eligible work while preserving pinning, EDF and PI.");
}

static void limit_and_idle_lane(void)
{
    struct run_queue q = {.online = 3};
    struct run_link links[3] = {0};
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    run_queue_sample(&q, 0, UINT64_MAX / 2, UINT64_MAX);
    assert(q.cpu[0].load == 16);
    q.weighted = false;
    run_queue_push_policy(&q, &links[0], 10, 0, 3, 0, false, 0);
    run_queue_push_policy(&q, &links[1], 11, 0, 1, 0, false, 0);
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 11 && picks[1] == 10 && stolen == 1 && !q.ready);
    q.online = 0x80000001u;
    run_queue_push_policy(&q, &links[2], 12, 31, 0x80000000u, 0, false, 0);
    assert(!links[2].queued);
    q.online = 3;
    run_queue_push_policy(&q, &links[1], 11, 0, 1, 0, false, 0);
    links[1].affinity = 2;
    assert(run_queue_select(&q, picks, &stolen) == 2 && picks[1] == 11 && stolen == 1);
    puts("PASS: overflow-safe utilization and idle lane reassignment preserve pinned work and affinity.");
}

static void affinity_chain(void)
{
    struct run_queue q = {.online = 15};
    struct run_link links[4] = {0};
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    run_queue_push_policy(&q, &links[0], 10, 0, 3, 0, false, 100);
    run_queue_push_policy(&q, &links[1], 11, 1, 6, 0, false, 200);
    run_queue_push_policy(&q, &links[2], 12, 2, 12, 0, false, 300);
    run_queue_push_policy(&q, &links[3], 13, 0, 1, 0, false, 400);
    assert(run_queue_select(&q, picks, &stolen) == 15 && !q.ready && stolen == 3);
    assert(picks[0] == 13 && picks[1] == 10 && picks[2] == 11 && picks[3] == 12);
    puts("PASS: three-hop affinity repair fills all eligible lanes without dropping selected tasks.");
}

static unsigned maximum_matching(const unsigned masks[4], unsigned task, unsigned busy)
{
    if (task == 4) { return 0; }
    unsigned best = maximum_matching(masks, task + 1, busy);
    for (unsigned cpu = 0; cpu < 4; ++cpu) {
        unsigned bit = 1u << cpu;
        if (!(masks[task] & bit) || (busy & bit)) { continue; }
        unsigned count = 1 + maximum_matching(masks, task + 1, busy | bit);
        if (count > best) { best = count; }
    }
    return best;
}

static void exhaustive_affinity(void)
{
    for (unsigned combination = 0; combination < 65536; ++combination) {
        struct run_queue q = {.online = 15};
        struct run_link links[4] = {0};
        unsigned masks[4], origins[4], picks[RUN_QUEUE_CPUS], stolen;
        for (unsigned task = 0; task < 4; ++task) {
            masks[task] = (combination >> (4 * task)) & 15;
            run_queue_push_policy(&q, &links[task], task, task, masks[task], 0, false, 0);
            origins[task] = links[task].cpu;
        }
        unsigned assigned = run_queue_select(&q, picks, &stolen), seen = 0, moved = 0;
        assert((unsigned)__builtin_popcount(assigned) == maximum_matching(masks, 0, 0));
        for (unsigned cpu = 0; cpu < 4; ++cpu) {
            if (!(assigned & (1u << cpu))) { continue; }
            unsigned task = picks[cpu];
            assert(task < 4 && !(seen & (1u << task)) && (masks[task] & (1u << cpu)));
            seen |= 1u << task;
            moved += origins[task] != cpu;
        }
        assert(moved == stolen);
        for (unsigned task = 0; task < 4; ++task) {
            assert(links[task].queued == (masks[task] != 0 && !(seen & (1u << task))));
        }
    }
    puts("PASS: all 65536 four-task affinity combinations match maximum dispatch cardinality.");
}

/* Task 544: with wake_to_idle, a task whose preferred CPU has queued work
 * goes to the nearest allowed CPU with an empty queue. */
static void wake_to_idle(void)
{
    struct run_queue q = {.online = 0xf, .wake_to_idle = true};
    struct run_link links[6] = {0};
    for (unsigned i = 0; i < 4; ++i) { run_queue_push(&q, &links[i], i, 1); }
    assert(links[0].cpu == 1 && links[1].cpu == 0 && links[2].cpu == 2 && links[3].cpu == 3 && q.wake_idle == 3);
    run_queue_push_policy(&q, &links[4], 4, 1, 0x2, 0, false, 0);
    assert(links[4].cpu == 1 && q.wake_idle == 3);
    run_queue_push_policy(&q, &links[5], 5, 2, 0xf, 0, false, 500);
    assert(links[5].cpu == 2 && q.wake_idle == 3);
    puts("PASS: a waking task goes to the nearest empty allowed CPU; pinned and deadline tasks stay put.");
}

/* Task 542: a lane runs its deadline task first, then the highest real-time
 * priority, then the lowest virtual runtime (first pushed among equals). */
static void fair_and_realtime(void)
{
    struct run_queue q = {.online = 1};
    struct run_link links[5] = {0};
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    static const uint64_t vruntime[4] = {50, 10, 30, 10};
    for (unsigned i = 0; i < 4; ++i) {
        run_queue_push_policy(&q, &links[i], i, 0, 1, 2, false, 0);
        links[i].vruntime = vruntime[i];
    }
    links[2].rt = 5;
    run_queue_push_policy(&q, &links[4], 4, 0, 1, 2, false, 900);
    static const unsigned order[5] = {4, 2, 1, 3, 0};
    for (unsigned i = 0; i < 5; ++i) { assert(run_queue_select(&q, picks, &stolen) == 1 && picks[0] == order[i]); }
    assert(!q.ready);
    puts("PASS: deadline, then real-time priority, then lowest virtual runtime with FIFO ties.");
}

/* Task 582: with fair_global, a lane takes the fair task with the lowest
 * virtual runtime from any queue, unless its own best is within
 * fair_locality of it; deadline and real-time tasks stay with their queue. */
static void global_fair(void)
{
    struct run_queue q = {.online = 3, .fair_global = true, .fair_locality = 50};
    struct run_link links[6] = {0};
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    static const uint64_t vruntime[4] = {100, 200, 1000, 1100};
    for (unsigned i = 0; i < 4; ++i) {
        run_queue_push_policy(&q, &links[i], i, i / 2, 3, 2, false, 0);
        links[i].vruntime = vruntime[i];
    }
    assert(links[0].cpu == 0 && links[1].cpu == 0 && links[2].cpu == 1 && links[3].cpu == 1);
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 0 && picks[1] == 1 && stolen == 1);
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 2 && picks[1] == 3 && stolen == 1 && !q.ready);

    /* Within the locality window a lane keeps its own task. */
    for (unsigned i = 0; i < 4; ++i) {
        run_queue_push_policy(&q, &links[i], i, i / 2, 3, 2, false, 0);
        links[i].vruntime = i < 2 ? 100 + i : 130 + i;
    }
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 0 && picks[1] == 2 && !stolen);
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 1 && picks[1] == 3 && !stolen && !q.ready);

    /* A remote deadline or real-time task is not taken as fair work, and an
     * empty lane still finds the best fair task. */
    run_queue_push_policy(&q, &links[0], 0, 0, 3, 2, false, 0);
    links[0].vruntime = 500;
    run_queue_push_policy(&q, &links[1], 1, 0, 3, 2, false, 0);
    links[1].vruntime = 10;
    links[1].rt = 7;
    run_queue_push_policy(&q, &links[2], 2, 0, 3, 2, false, 0);
    links[2].vruntime = 400;
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 1 && picks[1] == 2 && stolen == 1);
    assert(run_queue_select(&q, picks, &stolen) == 1 && picks[0] == 0 && !q.ready);

    /* Affinity still binds: a task allowed only on CPU 0 is not run on CPU 1. */
    run_queue_push_policy(&q, &links[4], 4, 0, 1, 2, false, 0);
    links[4].vruntime = 1;
    run_queue_push_policy(&q, &links[5], 5, 1, 3, 2, false, 0);
    links[5].vruntime = 900;
    assert(run_queue_select(&q, picks, &stolen) == 3 && picks[0] == 4 && picks[1] == 5 && !q.ready);
    puts(
        "PASS: fair tasks are chosen across CPUs by virtual runtime, keeping locality, priority classes and affinity.");
}

int main(void)
{
    unsigned picks[RUN_QUEUE_CPUS], stolen;
    struct run_link links[TEST_SLOTS] = {0};
    /* Every lane online: each round gives each CPU the next slot. */
    const unsigned all = (1u << RUN_QUEUE_CPUS) - 1;
    struct run_queue q = {.online = all};
    for (unsigned i = 0; i < TEST_SLOTS; ++i) { run_queue_push(&q, &links[i], i, RUN_QUEUE_CPUS); }
    assert(q.ready == TEST_SLOTS && TEST_SLOTS % RUN_QUEUE_CPUS == 0);
    for (unsigned round = 0; round < TEST_SLOTS / RUN_QUEUE_CPUS; ++round) {
        assert(run_queue_select(&q, picks, &stolen) == all && !stolen);
        for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) { assert(picks[cpu] == round * RUN_QUEUE_CPUS + cpu); }
    }
    assert(!q.ready && !run_queue_select(&q, picks, &stolen) && !stolen);
    fair_and_realtime();
    wake_to_idle();

    q = (struct run_queue){.online = 0xd};
    run_queue_push(&q, &links[31], 31, 3);
    run_queue_push(&q, &links[31], 31, 0);
    assert(q.ready == 1);
    assert(run_queue_select(&q, picks, &stolen) == 8 && picks[3] == 31 && !stolen);
    run_queue_push(&q, &links[31], 31, 1);
    assert(run_queue_select(&q, picks, &stolen) == 1 && picks[0] == 31 && !stolen);

    for (unsigned i = 0; i < 7; ++i) { run_queue_push(&q, &links[i], i, 3); }
    run_queue_remove(&q, &links[0]);
    run_queue_remove(&q, &links[3]);
    run_queue_remove(&q, &links[6]);
    run_queue_remove(&q, &links[6]);
    run_queue_push(&q, &links[6], 6, 2);
    assert(run_queue_select(&q, picks, &stolen) == 0xd && stolen == 1);
    assert(picks[3] == 1 && picks[2] == 6 && picks[0] == 2);
    assert(run_queue_select(&q, picks, &stolen) == 9 && stolen == 1);
    assert(picks[3] == 4 && picks[0] == 5 && !q.ready);

    q = (struct run_queue){.online = 0xf};
    for (unsigned i = 0; i < 8; ++i) { run_queue_push(&q, &links[i], i, i < 3 ? 1 : 2); }
    assert(run_queue_select(&q, picks, &stolen) == 0xf && stolen == 2);
    assert(picks[1] == 0 && picks[2] == 3 && picks[0] == 4 && picks[3] == 5);
    assert(run_queue_select(&q, picks, &stolen) == 0xf && stolen == 2);
    assert(picks[1] == 1 && picks[2] == 6 && picks[0] == 2 && picks[3] == 7 && !q.ready);
    run_queue_push(&q, &links[0], 0x80000000u, 0);
    assert(run_queue_select(&q, picks, &stolen) == 1 && picks[0] == 0x80000000u);
    assert(!q.ready);
    puts("PASS: per-CPU FIFO, sparse topology, cancellation, slot reuse and oldest-task stealing.");
    affinity_edf();
    weighted_balance();
    limit_and_idle_lane();
    affinity_chain();
    exhaustive_affinity();
    global_fair();
    return 0;
}
