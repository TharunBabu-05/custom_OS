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

/* Calls made in multicore rounds. A brokered call ended its slice and was
 * finished by the boot CPU; the rest ran on the CPU that made them. */
static void slice_call_info(void)
{
    uint64_t local = 0, brokered = 0;
    for (uint64_t n = 0; n <= UOS_SYS_LAST; ++n) {
        uint64_t l, b;
        proc_slice_call_counts(n, &l, &b);
        local += l;
        brokered += b;
    }
    console_write("Kernel latency slice calls local=");
    console_u64(local);
    console_write(" brokered=");
    console_u64(brokered);
    console_write(" brokered_permille=");
    console_u64(local + brokered ? brokered * 1000 / (local + brokered) : 0);
    console_write("\n");
    uint64_t socket_local = 0, socket_brokered = 0;
    const unsigned data_calls[] = {UOS_SYS_TCP_WRITE, UOS_SYS_TCP_READ, UOS_SYS_UDP_SEND, UOS_SYS_UDP_RECV};
    for (unsigned i = 0; i < sizeof(data_calls) / sizeof(*data_calls); ++i) {
        uint64_t l, b;
        proc_slice_call_counts(data_calls[i], &l, &b);
        socket_local += l;
        socket_brokered += b;
    }
    console_write("Raw socket data calls local=");
    console_u64(socket_local);
    console_write(" brokered=");
    console_u64(socket_brokered);
    console_write("\n");
    console_write("Raw socket data CPUs");
    for (unsigned cpu = 0; cpu < RUN_QUEUE_CPUS; ++cpu) {
        console_write(" cpu");
        console_u64(cpu);
        console_write("=");
        console_u64(proc_slice_socket_cpu(cpu));
    }
    console_write("\n");
    uint64_t open_local, open_brokered, accept_local, accept_brokered, close_local, close_brokered;
    proc_slice_call_counts(UOS_SYS_TCP_OPEN, &open_local, &open_brokered);
    proc_slice_call_counts(UOS_SYS_TCP_ACCEPT, &accept_local, &accept_brokered);
    proc_slice_call_counts(UOS_SYS_TCP_CLOSE, &close_local, &close_brokered);
    console_write("Raw TCP connection calls open_local=");
    console_u64(open_local);
    console_write(" accept_local=");
    console_u64(accept_local);
    console_write(" close_local=");
    console_u64(close_local);
    console_write(" brokered=");
    console_u64(open_brokered + accept_brokered + close_brokered);
    console_write("\n");
    unsigned owned = 0;
    for (uint64_t n = 0; n <= UOS_SYS_LAST; ++n) { owned += proc_broker_owns(n); }
    uint64_t last, violations = proc_broker_violations(&last);
    console_write("Kernel latency broker owns=");
    console_u64(owned);
    console_write(" shared=");
    console_u64(UOS_SYS_LAST + 1 - owned);
    console_write(" violations=");
    console_u64(violations);
    if (violations) {
        console_write(" last=svc");
        console_u64(last);
    }
    console_write("\n");
    /* Every call number that was brokered at least once, most brokered first. */
    bool shown[UOS_SYS_LAST + 1] = {0};
    for (;;) {
        uint64_t best = UOS_SYS_LAST + 1, best_brokered = 0;
        for (uint64_t n = 0; n <= UOS_SYS_LAST; ++n) {
            uint64_t l, b;
            proc_slice_call_counts(n, &l, &b);
            if (!shown[n] && b > best_brokered) {
                best = n;
                best_brokered = b;
            }
        }
        if (best > UOS_SYS_LAST) { break; }
        shown[best] = true;
        uint64_t l, b;
        proc_slice_call_counts(best, &l, &b);
        console_write("Kernel latency brokered svc");
        console_u64(best);
        console_write(proc_broker_owns(best) ? " owner=broker" : " owner=shared");
        console_write(" brokered=");
        console_u64(b);
        console_write(" local=");
        console_u64(l);
        console_write("\n");
    }
}

void process_latency_info(bool reset)
{
    if (reset) {
        proc_zero(&latency, sizeof(latency));
        proc_slice_calls_reset();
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
    slice_call_info();
}
