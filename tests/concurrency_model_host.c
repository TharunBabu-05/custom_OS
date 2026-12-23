#include "host_assert.h"
#include "futex_queue.h"
#include "memory.h"
#include "probe_vm.h"
#include "rcu.h"
#include "run_queue.h"
#include <stdio.h>

static uint64_t workspace[(PMM_BITMAP_BYTES + PAGE_SIZE) / 8];

static void replay(unsigned *schedule, unsigned length)
{
    static const unsigned word = 0;
    struct shared_word key = {&word, 0};
    struct run_queue ready = {.online = 3};
    struct run_link tasks[2] = {0};
    struct futex_queue waits = {0};
    struct futex_link waiters[2] = {0};
    struct rcu_domain domain = {0};
    unsigned pc[2] = {0}, dispatched = 0;
    uint64_t pages[2] = {0};
    bool gate = false;

    for (unsigned i = 0; i < length; ++i) {
        unsigned actor = schedule[i];
        if (actor == 2) {
            gate = true;
            struct futex_link *link;
            while ((link = futex_first(&waits, key))) {
                unsigned cpu = (unsigned)(link - waiters);
                futex_remove(&waits, link);
                run_queue_push_policy(&ready, &tasks[cpu], cpu, cpu, 1u << cpu, 1, false, 0);
            }
        } else if (pc[actor]++ == 0) {
            assert(page_alloc(&pages[actor]) && pages[actor] != pages[actor ^ 1u]);
        } else if (gate) {
            run_queue_push_policy(&ready, &tasks[actor], actor, actor, 1u << actor, 1, false, 0);
        } else {
            futex_enqueue(&waits, &waiters[actor], key);
        }

        if (!gate || !ready.ready) { continue; }
        unsigned slots[RUN_QUEUE_CPUS], stolen = 0;
        unsigned mask = run_queue_select(&ready, slots, &stolen);
        assert(mask && !(mask & ~3u) && !stolen);
        for (unsigned cpu = 0; cpu < 2; ++cpu) {
            unsigned bit = 1u << cpu;
            if (!(mask & bit)) { continue; }
            unsigned slot;
            assert(slots[cpu] == cpu && !(dispatched & bit) && pc[cpu] == 2);
            unsigned snapshot = rcu_read_lock(&domain, cpu);
            assert(rcu_write_slot(&domain, &slot) && slot != snapshot);
            rcu_publish(&domain);
            assert(rcu_write_slot(&domain, &slot) && slot != snapshot);
            rcu_publish(&domain);
            assert(!rcu_write_slot(&domain, &slot));
            rcu_read_unlock(&domain, cpu);
            assert(rcu_write_slot(&domain, &slot) && slot == snapshot);
            assert(page_free(pages[cpu]));
            pages[cpu] = 0;
            dispatched |= bit;
        }
    }
    assert(dispatched == 3 && !ready.ready && !futex_first(&waits, key));
    assert(pages_stats().free_pages == 2);
}

static void enumerate(unsigned schedule[5], unsigned left[3], unsigned depth, unsigned *count)
{
    if (depth == 5) {
        replay(schedule, 5);
        ++*count;
        return;
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (!left[i]) { continue; }
        --left[i];
        schedule[depth] = i;
        enumerate(schedule, left, depth + 1, count);
        ++left[i];
    }
}

static void verifier(void)
{
    struct probe_program p = {
        .count = 7,
        .code = {
            {PROBE_CONTEXT, 0, 0, 0, PROBE_VALUE},
            {PROBE_SAVE, 0, 0, 0, 0},
            {PROBE_LOAD, 1, 0, 0, 0},
            {PROBE_COUNT, 0, 1, 0, 1},
            {PROBE_LOOP, 0, 0, 3, 3},
            {PROBE_HISTOGRAM, 0, 0, 2, 0},
            {PROBE_EXIT, 0, 0, 0, 0}}};
    struct probe_context fields = {{0, 7, 0}};
    uint64_t totals[PROBE_COUNTERS] = {0};
    assert(probe_verify(&p));
    probe_run(&p, &fields, totals);
    assert(totals[1] == 29 && !totals[0] && !totals[2]);
    p.code[4].aux = 17;
    assert(!probe_verify(&p));
    p.code[4].aux = 3;
    p.code[2].imm = 8;
    assert(!probe_verify(&p));
    p.code[2].imm = 0;
    p.code[1] = (struct probe_instruction){PROBE_JZ, 0, 0, 0, 3};
    assert(!probe_verify(&p));
    p.code[1] = (struct probe_instruction){PROBE_IMM, 8, 0, 0, 0};
    assert(!probe_verify(&p));
    static const unsigned char bad[8] = {99};
    assert(!probe_decode(bad, sizeof(bad), &p) && !probe_decode(bad, 7, &p));
}

int main(void)
{
    struct memory_map map = {.ram = {{PAGE_SIZE, 2 * PAGE_SIZE}}, .ram_count = 1};
    assert(memory_normalize(&map) && pages_init(&map, workspace, sizeof(workspace)));
    unsigned schedule[5], left[] = {2, 2, 1}, count = 0;
    enumerate(schedule, left, 0, &count);
    assert(count == 30);
    verifier();
    puts("PASS: production run queue, futex, RCU and PMM replayed under 30 schedules.");
    puts("PASS: verifier checks stack, runtime bounds, registers and bytecode encoding.");
}
