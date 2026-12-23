#include "process_internal.h"

/* How long the kernel blocks (docs/adr/0006-kernel-concurrency.md, stage 1).
 * Every exception taken from EL0, handled directly or brokered from a worker
 * CPU, is timed around proc_dispatch_exception(). The kernel runs with IRQs
 * masked for that whole interval, so the maximum is the longest stretch in
 * which no other process or interrupt could make progress on the boot CPU. */
enum { SLOTS = PROC_LATENCY_FAULT + 1, BUCKETS = 7 };
static const uint64_t bucket_us[BUCKETS - 1] = {10, 100, 1000, 10000, 100000, 1000000};
static struct {
    uint64_t samples, total_ticks, max_ticks, max_slot;
    uint64_t buckets[BUCKETS];
    uint64_t count[SLOTS], slot_max_ticks[SLOTS];
} latency;

static uint64_t ticks_to_us(uint64_t ticks)
{
    uint64_t hz = timer_frequency();
    return hz ? proc_ticks_us(ticks, hz) : 0;
}

void proc_latency_record(uint64_t slot, uint64_t ticks)
{
    if (slot >= SLOTS) { slot = PROC_LATENCY_FAULT; }
    ++latency.samples;
    latency.total_ticks += ticks;
    if (ticks > latency.max_ticks) {
        latency.max_ticks = ticks;
        latency.max_slot = slot;
    }
    ++latency.count[slot];
    if (ticks > latency.slot_max_ticks[slot]) { latency.slot_max_ticks[slot] = ticks; }
    uint64_t us = ticks_to_us(ticks);
    unsigned bucket = 0;
    while (bucket < BUCKETS - 1 && us >= bucket_us[bucket]) { ++bucket; }
    ++latency.buckets[bucket];
}

static void slot_name(uint64_t slot)
{
    if (slot == PROC_LATENCY_IRQ) {
        console_write("irq");
    } else if (slot == PROC_LATENCY_DATA_ABORT) {
        console_write("data-abort");
    } else if (slot == PROC_LATENCY_INSTRUCTION_ABORT) {
        console_write("instruction-abort");
    } else if (slot == PROC_LATENCY_FP_TRAP) {
        console_write("fp-trap");
    } else if (slot == PROC_LATENCY_FATAL_FAULT) {
        console_write("fatal-fault");
    } else if (slot == PROC_LATENCY_FAULT) {
        console_write("other-exception");
    } else {
        console_write("svc");
        console_u64(slot);
    }
}

void process_latency_info(bool reset)
{
    if (reset) {
        proc_zero(&latency, sizeof(latency));
        console_write("Kernel latency counters reset.\n");
        return;
    }
    console_write("Kernel latency v1 samples=");
    console_u64(latency.samples);
    console_write(" mean_us=");
    console_u64(latency.samples ? ticks_to_us(latency.total_ticks / latency.samples) : 0);
    console_write(" max_us=");
    console_u64(ticks_to_us(latency.max_ticks));
    console_write(" max_source=");
    slot_name(latency.max_slot);
    static const char *const names[BUCKETS] = {"lt10us", "lt100us", "lt1ms", "lt10ms", "lt100ms", "lt1s", "ge1s"};
    for (unsigned i = 0; i < BUCKETS; ++i) {
        console_write(" ");
        console_write(names[i]);
        console_write("=");
        console_u64(latency.buckets[i]);
    }
    console_write("\n");
    /* The five slowest sources, by their worst single interval. */
    bool shown[SLOTS] = {0};
    for (unsigned rank = 0; rank < 5; ++rank) {
        uint64_t best = SLOTS;
        for (uint64_t s = 0; s < SLOTS; ++s) {
            if (!shown[s] && latency.count[s] &&
                (best == SLOTS || latency.slot_max_ticks[s] > latency.slot_max_ticks[best])) {
                best = s;
            }
        }
        if (best == SLOTS) { break; }
        shown[best] = true;
        console_write("Kernel latency slowest source=");
        slot_name(best);
        console_write(" max_us=");
        console_u64(ticks_to_us(latency.slot_max_ticks[best]));
        console_write(" count=");
        console_u64(latency.count[best]);
        console_write("\n");
    }
}
