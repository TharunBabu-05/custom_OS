#include "flight.h"
#include "console.h"
#include "cpu.h"
#include "irq.h"
#include "rcu.h"
#include "smp_lock.h"
#include "vfs.h"
#include "heap.h"
#include "memory.h"
#include "user_abi.h"

enum { FLIGHT_ROWS = 256, FLIGHT_CPUS = SMP_LOCK_SLOTS };
struct trace_row {
    uint64_t stamp, tick, kind, code, value, elapsed;
};
struct trace_lane {
    uint64_t head, preempt[2];
    struct trace_row rows[FLIGHT_ROWS];
} __attribute__((aligned(64)));

static _Alignas(64) struct trace_lane lanes[FLIGHT_CPUS];
static uint64_t first_head[FLIGHT_CPUS], origin;
static uint64_t first_preempt[FLIGHT_CPUS][2];
struct allocator_totals {
    uint64_t heap_alloc, heap_free, buddy_alloc, buddy_free, pcp_alloc, pcp_free;
};
static struct allocator_totals first_allocators, last_allocators;
unsigned flight_recording, flight_probes;

struct hook_program {
    uint64_t generation;
    struct probe_program program;
};
struct hook_bank {
    struct rcu_domain domain;
    struct hook_program bank[RCU_SLOTS];
    struct {
        uint64_t generation, counters[PROBE_COUNTERS];
    } lane[FLIGHT_CPUS];
};
static struct hook_bank hooks[PROBE_HOOKS];
_Static_assert((unsigned)RCU_CPUS >= (unsigned)FLIGHT_CPUS, "probe readers use flight_cpu() as their RCU slot");

static unsigned flight_cpu(void)
{
    unsigned slot = smp_current_slot();
    return slot == SMP_LOCK_BOOT ? 0 : slot + 1;
}

void flight_record(unsigned kind, uint64_t tick, uint64_t code, uint64_t value, uint64_t elapsed)
{
    if (!flight_active()) { return; }
    uint64_t saved = irq_save();
    struct trace_lane *lane = &lanes[flight_cpu()];
    uint64_t next = __atomic_load_n(&lane->head, __ATOMIC_RELAXED) + 1;
    struct trace_row *row = &lane->rows[(next - 1) % FLIGHT_ROWS];
    __atomic_store_n(&row->stamp, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&row->tick, tick, __ATOMIC_RELAXED);
    __atomic_store_n(&row->kind, kind, __ATOMIC_RELAXED);
    __atomic_store_n(&row->code, code, __ATOMIC_RELAXED);
    __atomic_store_n(&row->value, value, __ATOMIC_RELAXED);
    __atomic_store_n(&row->elapsed, elapsed, __ATOMIC_RELAXED);
    __atomic_store_n(&row->stamp, next, __ATOMIC_RELEASE);
    __atomic_store_n(&lane->head, next, __ATOMIC_RELEASE);
    irq_restore(saved);
}

static bool read_row(unsigned cpu, uint64_t index, struct trace_row *copy)
{
    const struct trace_row *row = &lanes[cpu].rows[(index - 1) % FLIGHT_ROWS];
    if (__atomic_load_n(&row->stamp, __ATOMIC_ACQUIRE) != index) { return false; }
    copy->tick = __atomic_load_n(&row->tick, __ATOMIC_RELAXED);
    copy->kind = __atomic_load_n(&row->kind, __ATOMIC_RELAXED);
    copy->code = __atomic_load_n(&row->code, __ATOMIC_RELAXED);
    copy->value = __atomic_load_n(&row->value, __ATOMIC_RELAXED);
    copy->elapsed = __atomic_load_n(&row->elapsed, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(&row->stamp, __ATOMIC_RELAXED) == index;
}

unsigned flight_recent(struct flight_marker *markers, unsigned capacity)
{
    uint64_t head[FLIGHT_CPUS];
    for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
        head[cpu] = __atomic_load_n(&lanes[cpu].head, __ATOMIC_ACQUIRE);
    }
    unsigned count = 0;
    while (count < capacity) {
        struct trace_row latest = {0};
        unsigned selected = FLIGHT_CPUS;
        for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
            struct trace_row row;
            if (head[cpu] && read_row(cpu, head[cpu], &row) && (selected == FLIGHT_CPUS || row.tick > latest.tick)) {
                latest = row;
                selected = cpu;
            }
        }
        if (selected == FLIGHT_CPUS) { break; }
        markers[count++] = (struct flight_marker){latest.tick, latest.kind, latest.code, latest.value, selected};
        --head[selected];
    }
    return count;
}

static uint64_t nanoseconds(uint64_t ticks, uint64_t hz)
{ return (ticks / hz) * UINT64_C(1000000000) + (ticks % hz) * UINT64_C(1000000000) / hz; }

void flight_sample(unsigned hook, uint64_t code, uint64_t value)
{
    if (!flight_hook_active(hook)) { return; }
    uint64_t saved = irq_save();
    unsigned cpu = flight_cpu();
    struct hook_bank *bank = &hooks[hook];
    const struct hook_program *active = &bank->bank[rcu_read_lock(&bank->domain, cpu)];
    if (active->program.count) {
        uint64_t totals[PROBE_COUNTERS] = {0};
        uint64_t generation = __atomic_load_n(&bank->lane[cpu].generation, __ATOMIC_RELAXED);
        if (generation == active->generation) {
            for (unsigned i = 0; i < PROBE_COUNTERS; ++i) {
                totals[i] = __atomic_load_n(&bank->lane[cpu].counters[i], __ATOMIC_RELAXED);
            }
        } else {
            __atomic_store_n(&bank->lane[cpu].generation, 0, __ATOMIC_RELEASE);
        }
        struct probe_context context = {{code, value, cpu}};
        probe_run(&active->program, &context, totals);
        for (unsigned i = 0; i < PROBE_COUNTERS; ++i) {
            __atomic_store_n(&bank->lane[cpu].counters[i], totals[i], __ATOMIC_RELAXED);
        }
        __atomic_store_n(&bank->lane[cpu].generation, active->generation, __ATOMIC_RELEASE);
    }
    rcu_read_unlock(&bank->domain, cpu);
    irq_restore(saved);
}

void flight_rx(unsigned type, size_t bytes)
{
    if (flight_active()) { flight_record(FLIGHT_RX, timer_ticks(), type, bytes, 0); }
    flight_sample(PROBE_RX, type, bytes);
}

void flight_syscall(uint64_t code, uint64_t begin)
{
    uint64_t elapsed = timer_ticks() - begin;
    flight_record(FLIGHT_SYSCALL, begin, code, 0, elapsed);
    if (flight_hook_active(PROBE_SYSCALL)) {
        flight_sample(PROBE_SYSCALL, code, nanoseconds(elapsed, timer_frequency()));
    }
}

void flight_preempt(bool kernel)
{
    if (!flight_active()) { return; }
    uint64_t flags = irq_save();
    uint64_t *counter = &lanes[flight_cpu()].preempt[kernel];
    __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    irq_restore(flags);
}

static struct allocator_totals allocator_totals(void)
{
    struct heap_stats heap = heap_get_stats();
    struct page_stats pages = pages_stats();
    struct allocator_totals total = {heap.allocations,           heap.frees, pages.buddy_pages_allocated,
                                     pages.buddy_pages_released, 0,          0};
    for (unsigned slot = 0; slot < FLIGHT_CPUS; ++slot) {
        struct page_magazine_stats cache = pages_magazine_stats(slot);
        total.pcp_alloc += cache.alloc_hits;
        total.pcp_free += cache.free_hits;
    }
    return total;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool prefix(const char *text, const char *word)
{
    while (*word && *word == *text) {
        ++word;
        ++text;
    }
    return !*word;
}

static void micros(uint64_t ns)
{
    console_u64(ns / 1000);
    console_write(".");
    unsigned fraction = (unsigned)(ns % 1000);
    console_putc((char)('0' + fraction / 100));
    console_putc((char)('0' + fraction / 10 % 10));
    console_putc((char)('0' + fraction % 10));
}

static void flightview(void)
{
    static struct {
        uint64_t ticks, max;
        unsigned count;
    } syscall[UOS_SYS_LAST + 1];
    for (unsigned i = 0; i <= UOS_SYS_LAST; ++i) { syscall[i].ticks = syscall[i].max = syscall[i].count = 0; }
    if (!origin) {
        console_write("Start a recording with trace start.\n");
        return;
    }
    uint64_t lost = 0, calls = 0, preempt[2] = {0}, switches = 0, kernel_switches = 0;
    uint64_t hz = timer_frequency();
    for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
        for (unsigned kind = 0; kind < 2; ++kind) {
            preempt[kind] += __atomic_load_n(&lanes[cpu].preempt[kind], __ATOMIC_RELAXED) - first_preempt[cpu][kind];
        }
        uint64_t end = __atomic_load_n(&lanes[cpu].head, __ATOMIC_ACQUIRE), start = first_head[cpu];
        if (end - start > FLIGHT_ROWS) {
            lost += end - start - FLIGHT_ROWS;
            start = end - FLIGHT_ROWS;
        }
        for (uint64_t i = start; i < end; ++i) {
            struct trace_row row;
            if (!read_row(cpu, i + 1, &row)) {
                ++lost;
                continue;
            }
            switches += row.kind == FLIGHT_SWITCH;
            kernel_switches += row.kind == FLIGHT_KERNEL_SWITCH;
            if (row.kind == FLIGHT_SYSCALL && row.code <= UOS_SYS_LAST) {
                ++calls;
                ++syscall[row.code].count;
                syscall[row.code].ticks += row.elapsed;
                if (row.elapsed > syscall[row.code].max) { syscall[row.code].max = row.elapsed; }
            }
        }
    }
    console_write(flight_active() ? "Flight live" : "Flight stopped");
    console_write(" calls=");
    console_u64(calls);
    console_write(" overwritten=");
    console_u64(lost);
    console_write(" EL0_preemptions=");
    console_u64(preempt[0]);
    console_write(" EL1_preemptions=");
    console_u64(preempt[1]);
    console_write(" EL0_switch_samples=");
    console_u64(switches);
    console_write(" EL1_switch_samples=");
    console_u64(kernel_switches);
    console_write("\n");
    struct allocator_totals total = flight_active() ? allocator_totals() : last_allocators;
    console_write("Heap/slab alloc=");
    console_u64(total.heap_alloc - first_allocators.heap_alloc);
    console_write(" free=");
    console_u64(total.heap_free - first_allocators.heap_free);
    console_write(" PMM buddy pages alloc=");
    console_u64(total.buddy_alloc - first_allocators.buddy_alloc);
    console_write(" free=");
    console_u64(total.buddy_free - first_allocators.buddy_free);
    console_write(" PCP hits alloc=");
    console_u64(total.pcp_alloc - first_allocators.pcp_alloc);
    console_write(" free=");
    console_u64(total.pcp_free - first_allocators.pcp_free);
    console_write("\n");
    if (calls) { console_write("SYSCALL COUNT MEAN_US MAX_US\n"); }
    for (unsigned i = 0; i <= UOS_SYS_LAST; ++i) {
        if (!syscall[i].count) { continue; }
        console_u64(i);
        console_write(" ");
        console_u64(syscall[i].count);
        console_write(" ");
        micros(nanoseconds(syscall[i].ticks, hz) / syscall[i].count);
        console_write(" ");
        micros(nanoseconds(syscall[i].max, hz));
        console_write("\n");
    }
}

static void dump(void)
{
    static const char *const names[] = {"syscall",    "irq",           "switch",  "page-fault",
                                        "network-rx", "kernel-switch", "reclaim", "lock-contended"};
    uint64_t hz = timer_frequency(), lost = 0;
    bool comma = false;
    console_write("TRACE JSON BEGIN\n{\"traceEvents\":[\n");
    for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
        uint64_t end = __atomic_load_n(&lanes[cpu].head, __ATOMIC_ACQUIRE), start = first_head[cpu];
        if (end - start > FLIGHT_ROWS) {
            lost += end - start - FLIGHT_ROWS;
            start = end - FLIGHT_ROWS;
        }
        for (uint64_t i = start; i < end; ++i) {
            struct trace_row row;
            if (!read_row(cpu, i + 1, &row) || row.kind >= sizeof(names) / sizeof(*names)) {
                ++lost;
                continue;
            }
            if (comma) { console_write(",\n"); }
            comma = true;
            console_write("{\"name\":\"");
            console_write(names[row.kind]);
            console_write(row.kind == FLIGHT_SYSCALL ? "\",\"ph\":\"X\"" : "\",\"ph\":\"i\",\"s\":\"t\"");
            console_write(",\"pid\":1,\"tid\":");
            console_u64(cpu);
            uint64_t delta = row.tick > origin ? row.tick - origin : 0;
            console_write(",\"ts\":");
            micros(nanoseconds(delta, hz));
            if (row.kind == FLIGHT_SYSCALL) {
                console_write(",\"dur\":");
                micros(nanoseconds(row.elapsed, hz));
            }
            console_write(",\"args\":{\"code\":");
            console_u64(row.code);
            console_write(",\"value\":");
            console_u64(row.value);
            console_write("}}");
        }
    }
    console_write("\n],\"displayTimeUnit\":\"ns\",\"counter_hz\":");
    console_u64(hz);
    console_write(",\"overwritten\":");
    console_u64(lost);
    console_write("}\nTRACE JSON END\n");
}

static bool publish(unsigned hook, const struct probe_program *program)
{
    struct hook_bank *bank = &hooks[hook];
    unsigned slot;
    if (!rcu_write_slot(&bank->domain, &slot)) { return false; }
    uint64_t generation = __atomic_load_n(&bank->domain.epoch, __ATOMIC_RELAXED) + 1;
    bank->bank[slot] = (struct hook_program){.generation = generation, .program = *program};
    rcu_publish(&bank->domain);
    unsigned mask = __atomic_load_n(&flight_probes, __ATOMIC_RELAXED);
    unsigned bit = 1u << hook;
    __atomic_store_n(&flight_probes, program->count ? mask | bit : mask & ~bit, __ATOMIC_RELEASE);
    return true;
}

static void statistics(unsigned hook)
{
    const struct hook_bank *bank = &hooks[hook];
    const struct hook_program *program = &bank->bank[rcu_current(&bank->domain)];
    console_write(hook == PROBE_RX ? "Probe rx" : "Probe syscall");
    console_write(program->program.count ? " attached counters=" : " detached counters=");
    for (unsigned i = 0; i < PROBE_COUNTERS; ++i) {
        uint64_t all = 0;
        for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
            uint64_t gen = __atomic_load_n(&bank->lane[cpu].generation, __ATOMIC_ACQUIRE);
            if (gen != program->generation || !gen) { continue; }
            uint64_t n = __atomic_load_n(&bank->lane[cpu].counters[i], __ATOMIC_RELAXED);
            if (__atomic_load_n(&bank->lane[cpu].generation, __ATOMIC_ACQUIRE) == gen) {
                all = UINT64_MAX - all < n ? UINT64_MAX : all + n;
            }
        }
        if (i) { console_write(","); }
        console_u64(all);
    }
    console_write("\n");
}

static bool load_program(const char *path, struct probe_program *program)
{
    char absolute[RAMFS_PATH_MAX];
    bool directory;
    unsigned char bytes[8 * PROBE_INSNS];
    size_t read;
    uint32_t length;
    return *path == '/' && vfs_resolve("/", path, absolute, &directory) == FS_OK && !directory &&
        vfs_file_size(absolute, &length) == FS_OK && length <= sizeof(bytes) &&
        vfs_read(absolute, 0, bytes, length, &read) == FS_OK && read == length && probe_decode(bytes, read, program);
}

static bool probe_command(const char *line)
{
    unsigned hook;
    if (prefix(line, "probe syscall")) {
        hook = PROBE_SYSCALL;
        line += 13;
    } else if (prefix(line, "probe rx")) {
        hook = PROBE_RX;
        line += 8;
    } else {
        return false;
    }
    if (!*line) {
        statistics(hook);
        return true;
    }
    struct probe_program program = {0};
    if (same(line, " default")) {
        if (hook == PROBE_SYSCALL) {
            program = (struct probe_program){
                .count = 3,
                .code = {
                    {PROBE_CONTEXT, 0, 0, 0, PROBE_VALUE}, {PROBE_HISTOGRAM, 0, 0, 10, 0}, {PROBE_EXIT, 0, 0, 0, 0}}};
        } else {
            program = (struct probe_program){
                .count = 5,
                .code = {
                    {PROBE_IMM, 0, 0, 0, 1},
                    {PROBE_COUNT, 0, 0, 0, 0},
                    {PROBE_CONTEXT, 0, 0, 0, PROBE_VALUE},
                    {PROBE_COUNT, 0, 0, 0, 1},
                    {PROBE_EXIT, 0, 0, 0, 0}}};
        }
        if (!probe_verify(&program)) {
            console_write("Probe rejected.\n");
            return true;
        }
    } else if (prefix(line, " load ")) {
        if (!load_program(line + 6, &program)) {
            console_write("Probe rejected. Active program retained.\n");
            return true;
        }
    } else if (!same(line, " off")) {
        return false;
    }
    console_write(
        publish(hook, &program) ? (program.count ? "Probe attached.\n" : "Probe detached.\n")
                                : "Probe readers busy. Active program retained.\n");
    return true;
}

bool flight_command(const char *line)
{
    if (same(line, "flightview")) {
        flightview();
        return true;
    }
    if (prefix(line, "probe ") && probe_command(line)) { return true; }
    if (same(line, "trace start")) {
        if (flight_active()) {
            console_write("Trace is already recording.\n");
            return true;
        }
        origin = timer_ticks();
        first_allocators = allocator_totals();
        for (unsigned cpu = 0; cpu < FLIGHT_CPUS; ++cpu) {
            first_head[cpu] = __atomic_load_n(&lanes[cpu].head, __ATOMIC_ACQUIRE);
            for (unsigned kind = 0; kind < 2; ++kind) {
                first_preempt[cpu][kind] = __atomic_load_n(&lanes[cpu].preempt[kind], __ATOMIC_RELAXED);
            }
        }
        __atomic_store_n(&flight_recording, 1, __ATOMIC_RELEASE);
        console_write("Trace recording.\n");
        return true;
    }
    if (same(line, "trace stop")) {
        if (flight_active()) { last_allocators = allocator_totals(); }
        __atomic_store_n(&flight_recording, 0, __ATOMIC_RELEASE);
        console_write("Trace stopped.\n");
        return true;
    }
    if (same(line, "trace dump")) {
        if (flight_active()) {
            console_write("Stop the trace before exporting.\n");
        } else {
            dump();
        }
        return true;
    }
    if (same(line, "trace") || same(line, "probe")) {
        console_write("trace start | stop | dump\nprobe syscall|rx [default|load /PATH|off]\n");
        return true;
    }
    return false;
}
