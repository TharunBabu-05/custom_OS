#include "cpu_idle.h"
#include "console.h"
#include "cpu.h"
#include "run_queue.h"

/* mode: 0 not idle, else enum idle_state + 1. suspend and suspends are the
 * PSCI CPU_SUSPEND standby state (task 584). */
struct idle_sample {
    uint64_t online_since, online, wfi, wfe, began, entries, events, suspend, suspends;
    unsigned mode, version;
    struct idle_governor governor;
};
static struct idle_sample cpu_samples[RUN_QUEUE_CPUS];
static bool suspend_available;

void cpu_idle_set_suspend(bool available) { __atomic_store_n(&suspend_available, available, __ATOMIC_RELEASE); }
bool cpu_idle_suspend_available(void) { return __atomic_load_n(&suspend_available, __ATOMIC_ACQUIRE); }

static uint64_t microseconds(uint64_t ticks, uint64_t hz);

enum idle_state cpu_idle_choose(unsigned cpu, uint64_t until_ticks)
{
    if (cpu >= RUN_QUEUE_CPUS) { return IDLE_WFI; }
    return idle_governor_choose(
        &cpu_samples[cpu].governor, microseconds(until_ticks, timer_frequency()), IDLE_SUSPEND_RESIDENCY_US,
        cpu_idle_suspend_available());
}

static uint64_t load(const uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void store(uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

/* Each lane has one writer. Publish a complete sample to the monitor. */
static void update_begin(struct idle_sample *s)
{
    unsigned step = __atomic_load_n(&s->version, __ATOMIC_RELAXED);
    __atomic_store_n(&s->version, step + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static void update_end(struct idle_sample *s)
{
    unsigned step = __atomic_load_n(&s->version, __ATOMIC_RELAXED);
    __atomic_store_n(&s->version, step + 1, __ATOMIC_RELEASE);
}

void cpu_idle_start(unsigned cpu)
{
    if (cpu >= RUN_QUEUE_CPUS) { return; }
    struct idle_sample *s = &cpu_samples[cpu];
    update_begin(s);
    store(&s->online_since, timer_ticks());
    update_end(s);
}
void cpu_idle_stop(unsigned cpu)
{
    if (cpu >= RUN_QUEUE_CPUS) { return; }
    struct idle_sample *s = &cpu_samples[cpu];
    update_begin(s);
    uint64_t since = load(&s->online_since);
    if (since) { store(&s->online, load(&s->online) + timer_ticks() - since); }
    store(&s->online_since, 0);
    update_end(s);
}
void cpu_idle_enter(unsigned cpu, enum idle_state state)
{
    struct idle_sample *s = &cpu_samples[cpu];
    update_begin(s);
    store(&s->began, timer_ticks());
    __atomic_store_n(&s->mode, (unsigned)state + 1, __ATOMIC_RELEASE);
    update_end(s);
}
void cpu_idle_leave(unsigned cpu)
{
    struct idle_sample *s = &cpu_samples[cpu];
    update_begin(s);
    unsigned mode = __atomic_load_n(&s->mode, __ATOMIC_ACQUIRE);
    uint64_t elapsed = timer_ticks() - load(&s->began);
    if (mode == IDLE_SUSPEND + 1) {
        store(&s->suspend, load(&s->suspend) + elapsed);
        store(&s->suspends, load(&s->suspends) + 1);
    } else if (mode == IDLE_WFI + 1) {
        store(&s->wfi, load(&s->wfi) + elapsed);
        store(&s->entries, load(&s->entries) + 1);
    } else {
        store(&s->wfe, load(&s->wfe) + elapsed);
        store(&s->events, load(&s->events) + 1);
    }
    /* Only waits that could sleep train the governor: a WFE wakes on any
     * event and says nothing about how long the CPU stays idle. */
    if (mode != IDLE_WFE + 1) { idle_governor_update(&s->governor, microseconds(elapsed, timer_frequency())); }
    __atomic_store_n(&s->mode, 0, __ATOMIC_RELEASE);
    update_end(s);
}
static uint64_t microseconds(uint64_t ticks, uint64_t hz)
{ return hz ? ticks / hz * 1000000 + (ticks % hz) * 1000000 / hz : 0; }
struct idle_reading {
    bool online;
    uint64_t nonidle, wfi, wfe, suspend, wfi_entries, wfe_entries, suspends;
};
/* A consistent sample of one CPU's lane, in counter ticks. */
static struct idle_reading read_sample(unsigned cpu)
{
    const struct idle_sample *s = &cpu_samples[cpu];
    unsigned mode, version;
    uint64_t active, since, now, wfi, wfe, online, wfi_entries, wfe_entries, suspend, suspends;
    do {
        version = __atomic_load_n(&s->version, __ATOMIC_ACQUIRE);
        active = load(&s->online_since);
        since = load(&s->began);
        now = timer_ticks();
        mode = __atomic_load_n(&s->mode, __ATOMIC_ACQUIRE);
        wfi = load(&s->wfi);
        wfe = load(&s->wfe);
        online = load(&s->online);
        wfi_entries = load(&s->entries);
        wfe_entries = load(&s->events);
        suspend = load(&s->suspend);
        suspends = load(&s->suspends);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    } while ((version & 1) || version != __atomic_load_n(&s->version, __ATOMIC_RELAXED));
    if (mode == IDLE_WFI + 1 && since <= now) { wfi += now - since; }
    if (mode == IDLE_WFE + 1 && since <= now) { wfe += now - since; }
    if (mode == IDLE_SUSPEND + 1 && since <= now) { suspend += now - since; }
    if (active && active <= now) { online += now - active; }
    uint64_t idle = wfi + wfe + suspend;
    return (struct idle_reading){
        .online = active != 0,
        .nonidle = online > idle ? online - idle : 0,
        .wfi = wfi,
        .wfe = wfe,
        .suspend = suspend,
        .wfi_entries = wfi_entries,
        .wfe_entries = wfe_entries,
        .suspends = suspends};
}

bool cpu_idle_usage(unsigned cpu, uint64_t *active_us, uint64_t *idle_us)
{
    if (cpu >= RUN_QUEUE_CPUS) { return false; }
    struct idle_reading r = read_sample(cpu);
    uint64_t hz = timer_frequency();
    *active_us = microseconds(r.nonidle, hz);
    *idle_us = microseconds(r.wfi + r.wfe + r.suspend, hz);
    return r.online;
}

bool cpu_idle_command(const char *line)
{
    const char *name = "cpuidle";
    while (*name && *name == *line) {
        ++name;
        ++line;
    }
    if (*name || *line) { return false; }
    uint64_t hz = timer_frequency();
    for (unsigned i = 0; i < RUN_QUEUE_CPUS; ++i) {
        struct idle_reading r = read_sample(i);
        console_write("CPU ");
        console_u64(i);
        console_write(r.online ? " online" : " offline");
        console_write(" active_us=");
        console_u64(microseconds(r.nonidle, hz));
        console_write(" wfi_us=");
        console_u64(microseconds(r.wfi, hz));
        console_write(" wfe_us=");
        console_u64(microseconds(r.wfe, hz));
        console_write(" wfi_entries=");
        console_u64(r.wfi_entries);
        console_write(" wfe_entries=");
        console_u64(r.wfe_entries);
        console_write(" suspend_us=");
        console_u64(microseconds(r.suspend, hz));
        console_write(" suspend_entries=");
        console_u64(r.suspends);
        console_write("\n");
    }
    return true;
}
