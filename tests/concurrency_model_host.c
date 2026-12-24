#include "host_assert.h"
#include "../kernel/process/fd_table.h"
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

/* Descriptor tables (task 529): two readers copy slots 0 and 1 and then
 * use what they copied; one thread closes slot 0, one dups slot 0 onto
 * slot 1, one closes slot 1. Every step is atomic under the descriptor
 * lock. The round boundary then releases what was detached. */
enum { FD_MODEL_FILE = 3, FD_MODEL_SLOTS = 4, FD_MODEL_ACTORS = 5, FD_MODEL_STEPS = 7 };
struct fd_model {
    struct numbered_fd table[FD_MODEL_SLOTS];
    struct fd_deferred deferred;
    struct numbered_fd seen[2];
    bool released[3];
    unsigned releases[3], finished, failed, use_after_release;
};

static void fd_model_release(struct fd_model *m, struct numbered_fd fd)
{
    assert(fd.kind == FD_MODEL_FILE && fd.token >= 1 && fd.token <= 2);
    if (m->released[fd.token]) { ++m->use_after_release; }
    m->released[fd.token] = true;
    ++m->releases[fd.token];
}

static void fd_model_defer_now(struct fd_model *m)
{
    for (unsigned i = 0; i < m->deferred.count; ++i) { fd_model_release(m, m->deferred.entries[i]); }
    m->deferred.count = 0;
}

static void fd_model_step(struct fd_model *m, unsigned actor, unsigned step, bool immediate)
{
    if (actor < 2) {
        if (!step) {
            m->seen[actor] = m->table[actor];
        } else if (m->seen[actor].kind == FD_MODEL_FILE) {
            if (m->released[m->seen[actor].token]) { ++m->use_after_release; }
            ++m->finished;
        } else {
            assert(!m->seen[actor].kind);
            ++m->failed;
        }
        return;
    }
    bool ok = actor == 3 ? fd_table_dup_deferred(m->table, FD_MODEL_SLOTS, 0, 1, 0, 0, FD_MODEL_FILE, &m->deferred)
                         : !m->table[actor == 2 ? 0 : 1].kind ||
            fd_table_close_deferred(m->table, FD_MODEL_SLOTS, actor == 2 ? 0 : 1, FD_MODEL_FILE, &m->deferred);
    /* Dup from an already closed slot is refused, as the boot CPU would. */
    assert(ok || (actor == 3 && !m->table[0].kind));
    if (immediate) { fd_model_defer_now(m); }
}

static unsigned fd_model_replay(const unsigned *schedule, bool immediate)
{
    struct fd_model m = {.table = {{.token = 1, .kind = FD_MODEL_FILE}, {.token = 2, .kind = FD_MODEL_FILE}}};
    unsigned step[FD_MODEL_ACTORS] = {0};
    for (unsigned i = 0; i < FD_MODEL_STEPS; ++i) {
        unsigned actor = schedule[i];
        fd_model_step(&m, actor, step[actor]++, immediate);
    }
    fd_model_defer_now(&m); /* the round boundary */
    if (immediate) { return m.use_after_release; }
    assert(!m.use_after_release && m.finished + m.failed == 2);
    for (uint64_t token = 1; token <= 2; ++token) {
        bool held = false;
        for (unsigned s = 0; s < FD_MODEL_SLOTS; ++s) {
            held |= m.table[s].kind == FD_MODEL_FILE && m.table[s].token == token;
        }
        /* Freed exactly once when no slot holds it, never while one does. */
        assert(held ? !m.releases[token] : m.releases[token] == 1);
    }
    return 0;
}

static void fd_model_enumerate(unsigned *schedule, unsigned *left, unsigned depth, unsigned *count, unsigned *unsafe)
{
    if (depth == FD_MODEL_STEPS) {
        (void)fd_model_replay(schedule, false);
        *unsafe += fd_model_replay(schedule, true) != 0;
        ++*count;
        return;
    }
    for (unsigned i = 0; i < FD_MODEL_ACTORS; ++i) {
        if (!left[i]) { continue; }
        --left[i];
        schedule[depth] = i;
        fd_model_enumerate(schedule, left, depth + 1, count, unsafe);
        ++left[i];
    }
}

static void descriptor_model(void)
{
    unsigned schedule[FD_MODEL_STEPS], left[FD_MODEL_ACTORS] = {2, 2, 1, 1, 1}, count = 0, unsafe = 0;
    fd_model_enumerate(schedule, left, 0, &count, &unsafe);
    assert(count == 1260);
    /* Releasing at close time instead of at the boundary must be caught. */
    assert(unsafe > 0);
    printf(
        "PASS: descriptor close, dup and read replayed under %u schedules; releasing at close time "
        "would use a freed file in %u of them.\n",
        count, unsafe);
    struct fd_deferred full = {.count = FD_DEFERRED_MAX};
    struct numbered_fd table[2] = {{.token = 1, .kind = FD_MODEL_FILE}, {.token = 1, .kind = FD_MODEL_FILE}};
    assert(!fd_table_close_deferred(table, 2, 0, FD_MODEL_FILE, &full) && table[0].kind);
    struct fd_deferred room = {0};
    assert(fd_table_close_deferred(table, 2, 0, FD_MODEL_FILE, &room) && !room.count && !table[0].kind);
    assert(fd_table_close_deferred(table, 2, 1, FD_MODEL_FILE, &room) && room.count == 1);
    struct fd_reference object = {.refs = 1};
    table[0] = (struct numbered_fd){.token = 5, .object = &object, .kind = FD_MODEL_FILE};
    assert(!fd_table_close_deferred(table, 2, 0, FD_MODEL_FILE, &room) && table[0].kind);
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
    descriptor_model();
    puts("PASS: production run queue, futex, RCU and PMM replayed under 30 schedules.");
    puts("PASS: verifier checks stack, runtime bounds, registers and bytecode encoding.");
}
