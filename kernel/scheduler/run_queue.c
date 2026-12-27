#include "run_queue.h"

static unsigned weight(unsigned priority) { return priority < 64 ? priority + 1 : 64; }

static unsigned pressure(const struct run_queue *q, unsigned cpu) { return q->cpu[cpu].weight * 64 + q->cpu[cpu].load; }

void run_queue_sample(struct run_queue *q, unsigned cpu, uint64_t busy, uint64_t total)
{
    if (cpu >= RUN_QUEUE_CPUS || !total) { return; }
    q->weighted = true;
    unsigned sample = 256;
    if (busy < total) {
        /* Eight binary fractional bits, with no overflowing busy*256. */
        sample = 0;
        for (unsigned bit = 0; bit < 8; ++bit) {
            sample <<= 1;
            if (busy >= total - busy) {
                busy -= total - busy;
                sample |= 1;
            } else {
                busy += busy;
            }
        }
    }
    q->cpu[cpu].load = (7 * q->cpu[cpu].load + sample + 4) / 8;
}

static bool precedes(const struct run_link *a, const struct run_link *b)
{ return a->deadline && (!b->deadline || a->deadline < b->deadline); }

void run_queue_push_policy(
    struct run_queue *q, struct run_link *link, unsigned slot, unsigned preferred_cpu, unsigned affinity,
    unsigned priority, bool inherited, uint64_t deadline)
{
    unsigned available = q->online & affinity & ((1u << RUN_QUEUE_CPUS) - 1);
    if (!available || link->queued) { return; }
    unsigned cpu = preferred_cpu;
    if (cpu >= RUN_QUEUE_CPUS || !(available & (1u << cpu))) {
        cpu = (unsigned)__builtin_ctz(available);
        for (unsigned i = cpu + 1; i < RUN_QUEUE_CPUS; ++i) {
            if ((available & (1u << i)) && q->cpu[i].count < q->cpu[cpu].count) { cpu = i; }
        }
    }
    if (q->weighted && !deadline && !inherited) {
        unsigned preferred = cpu;
        for (unsigned i = 0; i < RUN_QUEUE_CPUS; ++i) {
            if ((available & (1u << i)) && pressure(q, i) + 64 < pressure(q, cpu)) { cpu = i; }
        }
        if (cpu != preferred) { ++q->balanced; }
    }
    /* Wakeup placement (task 544): a task whose CPU already has queued work
     * goes to the nearest allowed CPU with an empty queue, if there is one. */
    if (q->wake_to_idle && !deadline && q->cpu[cpu].count) {
        unsigned nearest = RUN_QUEUE_CPUS;
        for (unsigned distance = 1; distance < RUN_QUEUE_CPUS && nearest == RUN_QUEUE_CPUS; ++distance) {
            unsigned below = cpu >= distance ? cpu - distance : RUN_QUEUE_CPUS, above = cpu + distance;
            if (below < RUN_QUEUE_CPUS && (available & (1u << below)) && !q->cpu[below].count) {
                nearest = below;
            } else if (above < RUN_QUEUE_CPUS && (available & (1u << above)) && !q->cpu[above].count) {
                nearest = above;
            }
        }
        if (nearest != RUN_QUEUE_CPUS) {
            cpu = nearest;
            ++q->wake_idle;
        }
    }
    *link = (struct run_link){
        .slot = slot,
        .cpu = cpu,
        .affinity = affinity,
        .priority = priority,
        .inherited = inherited,
        .deadline = deadline,
        .queued = true};
    struct run_link *previous = q->cpu[cpu].tail, *next = 0;
    while (previous && precedes(link, previous)) {
        next = previous;
        previous = previous->previous;
    }
    link->previous = previous;
    link->next = next;
    if (previous) {
        previous->next = link;
    } else {
        q->cpu[cpu].head = link;
    }
    if (next) {
        next->previous = link;
    } else {
        q->cpu[cpu].tail = link;
    }
    ++q->cpu[cpu].count;
    q->cpu[cpu].weight += weight(priority);
    ++q->ready;
    q->inherited += link->inherited;
}

void run_queue_push(struct run_queue *q, struct run_link *link, unsigned slot, unsigned preferred_cpu)
{ run_queue_push_policy(q, link, slot, preferred_cpu, q->online, 0, false, 0); }

static struct run_link *eligible_head(struct run_link *head, unsigned cpu, bool check_priority)
{
    struct run_link *fair = 0, *best = 0, *realtime = 0;
    bool inherited = false;
    for (struct run_link *p = head; p; p = p->next) {
        if (!(p->affinity & (1u << cpu))) { continue; }
        if (p->deadline) { return p; }
        if (p->rt && (!realtime || p->rt > realtime->rt)) { realtime = p; }
        if (!fair || p->vruntime < fair->vruntime) { fair = p; }
        if (!best || p->priority > best->priority) { best = p; }
        inherited |= p->inherited;
    }
    if (realtime) { return realtime; }
    return check_priority && inherited ? best : fair;
}

static bool plain_fair(const struct run_link *p) { return !p->deadline && !p->rt; }

/* The fair task with the lowest virtual runtime allowed on cpu, from any
 * queue (first found among equals). */
static struct run_link *global_fair_link(struct run_queue *q, unsigned cpu)
{
    struct run_link *best = 0;
    for (unsigned i = 0; i < RUN_QUEUE_CPUS; ++i) {
        for (struct run_link *p = q->cpu[i].head; p; p = p->next) {
            if ((p->affinity & (1u << cpu)) && plain_fair(p) && (!best || p->vruntime < best->vruntime)) { best = p; }
        }
    }
    return best;
}

/* A lane's own queue decides deadline, real-time and inherited-priority
 * work. For fair work, with fair_global, a lane takes a clearly better
 * task from another queue, so shares follow weights across CPUs rather
 * than within each queue (task 582). */
static struct run_link *lane_choice(struct run_queue *q, unsigned cpu)
{
    struct run_link *local = q->cpu[cpu].head ? eligible_head(q->cpu[cpu].head, cpu, q->inherited != 0) : 0;
    if (!q->fair_global || q->inherited || (local && !plain_fair(local))) { return local; }
    struct run_link *global = global_fair_link(q, cpu);
    if (global && (!local || global->vruntime + q->fair_locality < local->vruntime)) { return global; }
    return local;
}

void run_queue_remove(struct run_queue *q, struct run_link *link)
{
    if (!link->queued) { return; }
    unsigned cpu = link->cpu;
    struct run_link *previous = link->previous, *next = link->next;
    if (previous) {
        previous->next = next;
    } else {
        q->cpu[cpu].head = next;
    }
    if (next) {
        next->previous = previous;
    } else {
        q->cpu[cpu].tail = previous;
    }
    --q->cpu[cpu].count;
    q->cpu[cpu].weight -= weight(link->priority);
    --q->ready;
    q->inherited -= link->inherited;
    *link = (struct run_link){0};
}

static struct run_link *steal_candidate(struct run_queue *q, unsigned cpu)
{
    struct run_link *link = 0;
    for (unsigned i = 0; i < RUN_QUEUE_CPUS; ++i) {
        struct run_link *candidate = eligible_head(q->cpu[i].head, cpu, q->inherited != 0);
        if (!candidate) { continue; }
        if (!link || precedes(candidate, link) ||
            (!precedes(link, candidate) &&
             (q->weighted ? pressure(q, i) > pressure(q, link->cpu) : q->cpu[i].count > q->cpu[link->cpu].count))) {
            link = candidate;
        }
    }
    return link;
}

unsigned run_queue_select(struct run_queue *q, unsigned slots[RUN_QUEUE_CPUS], unsigned *stolen)
{
    unsigned assigned = 0;
    unsigned affinity[RUN_QUEUE_CPUS] = {0}, origin[RUN_QUEUE_CPUS] = {0};
    *stolen = 0;
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
        if (!(q->online & (1u << cpu)) || (!q->cpu[cpu].head && !q->fair_global)) { continue; }
        struct run_link *link = lane_choice(q, cpu);
        if (!link) { continue; }
        slots[cpu] = link->slot;
        affinity[cpu] = link->affinity;
        origin[cpu] = link->cpu;
        *stolen += link->cpu != cpu;
        run_queue_remove(q, link);
        assigned |= 1u << cpu;
    }
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS && q->ready; ++cpu) {
        if (!(q->online & (1u << cpu)) || (assigned & (1u << cpu))) { continue; }
        struct run_link *link = steal_candidate(q, cpu);
        if (!link) { continue; }
        slots[cpu] = link->slot;
        affinity[cpu] = link->affinity;
        origin[cpu] = link->cpu;
        run_queue_remove(q, link);
        assigned |= 1u << cpu;
        *stolen += origin[cpu] != cpu;
    }
    /* Find the shortest chain of compatible moves from an idle lane to
     * queued work. Explore each occupied lane at most once. Commit only
     * after a waiting task is found, preserving every existing selection. */
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS && q->ready; ++cpu) {
        if (!(q->online & (1u << cpu)) || (assigned & (1u << cpu))) { continue; }
        unsigned lanes[RUN_QUEUE_CPUS] = {cpu}, parent[RUN_QUEUE_CPUS];
        unsigned count = 1, visited = 1u << cpu;
        for (unsigned i = 0; i < count; ++i) {
            unsigned lane = lanes[i];
            struct run_link *waiting = eligible_head(q->cpu[lane].head, lane, q->inherited != 0);
            if (!waiting) { waiting = steal_candidate(q, lane); }
            if (waiting) {
                unsigned target = lane;
                unsigned path[RUN_QUEUE_CPUS], length = 0;
                while (lane != cpu) {
                    path[length++] = lane;
                    lane = parent[lane];
                }
                while (length) {
                    lane = path[--length];
                    unsigned destination = parent[lane];
                    *stolen -= origin[lane] != lane;
                    *stolen += origin[lane] != destination;
                    slots[destination] = slots[lane];
                    affinity[destination] = affinity[lane];
                    origin[destination] = origin[lane];
                }
                slots[target] = waiting->slot;
                affinity[target] = waiting->affinity;
                origin[target] = waiting->cpu;
                *stolen += origin[target] != target;
                run_queue_remove(q, waiting);
                assigned |= 1u << cpu;
                break;
            }
            for (unsigned donor = 0; donor < RUN_QUEUE_CPUS; ++donor) {
                unsigned bit = 1u << donor;
                if (!(assigned & bit) || (visited & bit) || !(affinity[donor] & (1u << lane))) { continue; }
                visited |= bit;
                parent[donor] = lane;
                lanes[count++] = donor;
            }
        }
    }
    return assigned;
}
