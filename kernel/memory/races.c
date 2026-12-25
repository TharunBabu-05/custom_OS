/* Kernel data race detector (task 566), -DataRaces builds.
 *
 * GCC's -fsanitize=thread makes every plain, volatile and atomic access in
 * the kernel call one of the __tsan_* hooks below; this file is never
 * instrumented. Like Linux's KCSAN it is a watchpoint sampler, not a
 * happens-before tracker:
 *
 * - every so many plain reads (and plain writes that are unaligned or wider
 *   than 8 bytes; aligned word writes count as atomic, KCSAN's default) one
 *   access arms a watchpoint, snapshots the value, waits a few microseconds
 *   with interrupts masked, then disarms it and reads the value again;
 * - every access on another CPU checks the armed watchpoints. A write that
 *   overlaps one, plain or marked, marks the conflict with its pc;
 * - a conflict is reported when the value also changed (KCSAN's
 *   value-change-only default), once per pair of pcs.
 *
 * Marked accesses (volatile and atomic) never arm a watchpoint. Atomics are
 * performed here with the __atomic builtins. The hooks read the CPU number,
 * the counter and DAIF directly, because every C helper elsewhere is itself
 * instrumented. */
#include "hardening.h"
#ifdef OUROS_KCSAN
#include "console.h"
#include "pac.h"
#include <stdint.h>
#include <string.h>

enum { WATCHPOINTS = 16, CPUS = 8, SKIP = 997, DELAY_US = 25, PAIRS = 64, TRACE = 4 };
#define ARMED (1ULL << 63)
#define WRITE (1ULL << 62)

struct watchpoint {
    uint64_t word; /* ARMED | WRITE? | size << 48 | address */
    uint64_t pc, other_pc;
    unsigned cpu, other_cpu, conflicts;
    bool other_write;
};
struct cpu_state {
    unsigned countdown;
    bool busy;
    uint64_t seed;
};
struct pair {
    uint64_t a, b;
};
static struct watchpoint watches[WATCHPOINTS];
static struct cpu_state cpus[CPUS];
static struct pair reported[PAIRS];
static unsigned seen_cpus;
static uint64_t samples, armed, conflicts, races, unknown_changes, suppressed;
static uintptr_t last_race_address;
static unsigned report_lock;
static uint64_t last_race_pcs[2];
static bool enabled = true;

extern const unsigned char __text_start[];

static unsigned this_cpu(void)
{
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return (unsigned)(mpidr & 0xff) % CPUS;
}
static uint64_t counter(void)
{
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}
static uint64_t frequency(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}
static uint64_t mask_irqs(void)
{
    uint64_t daif;
    __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif)::"memory");
    return daif;
}
static void restore_irqs(uint64_t daif) { __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory"); }

static bool overlaps(uint64_t word, uintptr_t address, size_t size)
{
    uintptr_t base = (uintptr_t)(word & 0xffffffffffffULL);
    size_t bytes = (size_t)((word >> 48) & 0x3f);
    return address < base + bytes && base < address + size;
}

static uint64_t load(uintptr_t address, size_t size)
{
    uint64_t value = 0;
    const volatile unsigned char *in = (const volatile unsigned char *)address;
    for (size_t i = 0; i < size && i < 8; ++i) { value |= (uint64_t)in[i] << (8 * i); }
    return value;
}

/* Another CPU's access against the armed watchpoints. */
static void check(uintptr_t address, size_t size, bool write, uintptr_t pc, unsigned cpu)
{
    for (unsigned i = 0; i < WATCHPOINTS; ++i) {
        struct watchpoint *w = &watches[i];
        uint64_t word = __atomic_load_n(&w->word, __ATOMIC_ACQUIRE);
        if (!(word & ARMED) || __atomic_load_n(&w->cpu, __ATOMIC_RELAXED) == cpu || !overlaps(word, address, size)) {
            continue;
        }
        if (!write && !(word & WRITE)) { continue; }
        if (__atomic_fetch_add(&w->conflicts, 1, __ATOMIC_ACQ_REL) == 0) {
            w->other_pc = pc;
            w->other_cpu = cpu;
            w->other_write = write;
        }
    }
}

static bool first_report(uint64_t a, uint64_t b)
{
    if (a > b) {
        uint64_t swap = a;
        a = b;
        b = swap;
    }
    for (unsigned i = 0; i < PAIRS; ++i) {
        if (reported[i].a == a && reported[i].b == b) { return false; }
        if (!reported[i].a) {
            reported[i] = (struct pair){a, b};
            return true;
        }
    }
    ++suppressed;
    return false;
}

static void print_access(const char *label, bool write, unsigned cpu, uint64_t pc)
{
    console_write(label);
    console_write(write ? "write by cpu=" : "read by cpu=");
    console_u64(cpu);
    console_write(" pc=");
    console_hex(pc);
}

static void report(const struct watchpoint *w, uintptr_t address, size_t size, uint64_t before, uint64_t after)
{
    ++races;
    last_race_address = address;
    last_race_pcs[0] = w->pc;
    last_race_pcs[1] = w->other_pc;
    /* One report at a time: several CPUs can find races together. */
    while (__atomic_exchange_n(&report_lock, 1, __ATOMIC_ACQUIRE)) { __asm__ volatile("yield"); }
    if (!first_report(w->pc, w->other_pc)) {
        __atomic_store_n(&report_lock, 0, __ATOMIC_RELEASE);
        return;
    }
    console_write("KCSAN: data race on ");
    console_u64(size);
    console_write(" bytes at ");
    console_hex(address);
    print_access(": ", (w->word & WRITE) != 0, w->cpu, w->pc);
    print_access(", ", w->other_write, w->other_cpu, w->other_pc);
    console_write(" value ");
    console_hex(before);
    console_write(" -> ");
    console_hex(after);
    console_write("\nKCSAN: watcher backtrace:");
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    for (unsigned depth = 0; depth < 12 && fp && !(fp & 15); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t lr = pac_strip(record[1]);
        if (depth >= 2 && lr > (uintptr_t)__text_start) {
            console_write(" pc=");
            console_hex(lr - 4);
        }
        if (record[0] <= fp || record[0] - fp > 0x10000) { break; }
        fp = record[0];
    }
    console_write("\n");
    __atomic_store_n(&report_lock, 0, __ATOMIC_RELEASE);
}

/* Arm a watchpoint on this access, wait, and look for a conflict. */
static void watch(uintptr_t address, size_t size, bool write, uintptr_t pc, unsigned cpu)
{
    struct watchpoint *w = NULL;
    uint64_t word = ARMED | (write ? WRITE : 0) | ((uint64_t)size << 48) | (address & 0xffffffffffffULL);
    for (unsigned i = 0; i < WATCHPOINTS && !w; ++i) {
        uint64_t idle = 0;
        if (__atomic_compare_exchange_n(&watches[i].word, &idle, ARMED, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            w = &watches[i];
        }
    }
    if (!w) { return; }
    w->pc = pc;
    w->cpu = cpu;
    __atomic_store_n(&w->conflicts, 0, __ATOMIC_RELAXED);
    uint64_t daif = mask_irqs();
    uint64_t before = load(address, size);
    __atomic_store_n(&w->word, word, __ATOMIC_RELEASE);
    ++armed;
    uint64_t start = counter(), wait = frequency() * DELAY_US / 1000000;
    while (counter() - start < wait) { __asm__ volatile("yield"); }
    __atomic_store_n(&w->word, ARMED, __ATOMIC_RELEASE);
    uint64_t after = load(address, size);
    unsigned hits = __atomic_load_n(&w->conflicts, __ATOMIC_ACQUIRE);
    restore_irqs(daif);
    if (hits) { ++conflicts; }
    if (hits && before != after) {
        report(w, address, size, before, after);
    } else if (!hits && before != after) {
        ++unknown_changes; /* DMA, assembly or an uninstrumented file wrote it. */
    }
    __atomic_store_n(&w->word, 0, __ATOMIC_RELEASE);
}

static void access(uintptr_t address, size_t size, bool write, bool marked, uintptr_t pc)
{
    if (!enabled || !size) { return; }
    unsigned cpu = this_cpu();
    struct cpu_state *state = &cpus[cpu];
    if (state->busy) { return; }
    state->busy = true;
    if (!(seen_cpus & (1u << cpu))) { __atomic_fetch_or(&seen_cpus, 1u << cpu, __ATOMIC_RELAXED); }
    check(address, size, write, pc, cpu);
    /* Only plain accesses are watched, and only once two CPUs have run. */
    bool watched_kind = !marked && (!write || size > 8 || (address & (size - 1)));
    if (watched_kind && (seen_cpus & (seen_cpus - 1)) && !state->countdown--) {
        state->seed = state->seed * 6364136223846793005ULL + 1442695040888963407ULL + cpu;
        state->countdown = SKIP / 2 + (unsigned)((state->seed >> 33) % SKIP);
        ++samples;
        watch(address, size, write, pc, cpu);
    }
    state->busy = false;
}

#define PC ((uintptr_t)__builtin_return_address(0) - 4)
#define PLAIN(size) \
    void __tsan_read##size(void *p); \
    void __tsan_read##size(void *p) { access((uintptr_t)p, size, false, false, PC); } \
    void __tsan_write##size(void *p); \
    void __tsan_write##size(void *p) { access((uintptr_t)p, size, true, false, PC); } \
    void __tsan_unaligned_read##size(void *p); \
    void __tsan_unaligned_read##size(void *p) { access((uintptr_t)p, size, false, false, PC); } \
    void __tsan_unaligned_write##size(void *p); \
    void __tsan_unaligned_write##size(void *p) { access((uintptr_t)p, size, true, false, PC); } \
    void __tsan_volatile_read##size(void *p); \
    void __tsan_volatile_read##size(void *p) { access((uintptr_t)p, size, false, true, PC); } \
    void __tsan_volatile_write##size(void *p); \
    void __tsan_volatile_write##size(void *p) { access((uintptr_t)p, size, true, true, PC); } \
    void __tsan_unaligned_volatile_read##size(void *p); \
    void __tsan_unaligned_volatile_read##size(void *p) { access((uintptr_t)p, size, false, true, PC); } \
    void __tsan_unaligned_volatile_write##size(void *p); \
    void __tsan_unaligned_volatile_write##size(void *p) { access((uintptr_t)p, size, true, true, PC); }
PLAIN(1)
PLAIN(2)
PLAIN(4)
PLAIN(8)
PLAIN(16)
void __tsan_read_range(void *p, size_t size);
void __tsan_read_range(void *p, size_t size) { access((uintptr_t)p, size < 8 ? size : 8, false, false, PC); }
void __tsan_write_range(void *p, size_t size);
void __tsan_write_range(void *p, size_t size) { access((uintptr_t)p, size < 8 ? size : 8, true, false, PC); }
void __tsan_init(void);
void __tsan_init(void) {}
void __tsan_func_entry(void *pc);
void __tsan_func_entry(void *pc) { (void)pc; }
void __tsan_func_exit(void);
void __tsan_func_exit(void) {}

/* Atomics are marked accesses: check the watchpoints, then do the
 * operation. GCC's memory orders equal the ABI's integers. */
#define ATOMICS(bits, type) \
    type __tsan_atomic##bits##_load(const volatile type *a, int order); \
    type __tsan_atomic##bits##_load(const volatile type *a, int order) \
    { \
        access((uintptr_t)a, sizeof(type), false, true, PC); \
        return __atomic_load_n(a, order); \
    } \
    void __tsan_atomic##bits##_store(volatile type *a, type v, int order); \
    void __tsan_atomic##bits##_store(volatile type *a, type v, int order) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        __atomic_store_n(a, v, order); \
    } \
    type __tsan_atomic##bits##_exchange(volatile type *a, type v, int order); \
    type __tsan_atomic##bits##_exchange(volatile type *a, type v, int order) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        return __atomic_exchange_n(a, v, order); \
    } \
    ATOMIC_RMW(bits, type, fetch_add) \
    ATOMIC_RMW(bits, type, fetch_sub) \
    ATOMIC_RMW(bits, type, fetch_and) \
    ATOMIC_RMW(bits, type, fetch_or) \
    ATOMIC_RMW(bits, type, fetch_xor) \
    ATOMIC_RMW(bits, type, fetch_nand) \
    int __tsan_atomic##bits##_compare_exchange_strong( \
        volatile type *a, type *expected, type v, int order, int failure); \
    int __tsan_atomic##bits##_compare_exchange_strong( \
        volatile type *a, type *expected, type v, int order, int failure) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        return __atomic_compare_exchange_n(a, expected, v, false, order, failure); \
    } \
    int __tsan_atomic##bits##_compare_exchange_weak(volatile type *a, type *expected, type v, int order, int failure); \
    int __tsan_atomic##bits##_compare_exchange_weak(volatile type *a, type *expected, type v, int order, int failure) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        return __atomic_compare_exchange_n(a, expected, v, true, order, failure); \
    } \
    type __tsan_atomic##bits##_compare_exchange_val(volatile type *a, type expected, type v, int order, int failure); \
    type __tsan_atomic##bits##_compare_exchange_val(volatile type *a, type expected, type v, int order, int failure) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        (void)__atomic_compare_exchange_n(a, &expected, v, false, order, failure); \
        return expected; \
    }
#define ATOMIC_RMW(bits, type, op) \
    type __tsan_atomic##bits##_##op(volatile type *a, type v, int order); \
    type __tsan_atomic##bits##_##op(volatile type *a, type v, int order) \
    { \
        access((uintptr_t)a, sizeof(type), true, true, PC); \
        return __atomic_##op(a, v, order); \
    }
ATOMICS(8, uint8_t)
ATOMICS(16, uint16_t)
ATOMICS(32, uint32_t)
ATOMICS(64, uint64_t)
void __tsan_atomic_thread_fence(int order);
void __tsan_atomic_thread_fence(int order) { __atomic_thread_fence(order); }
void __tsan_atomic_signal_fence(int order);
void __tsan_atomic_signal_fence(int order) { __atomic_signal_fence(order); }

/* kcsantest: two or more CPUs increment one plain counter. */
extern bool race_probe_run(unsigned milliseconds, uintptr_t *counter_address, unsigned *cpus_used);

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool races_command(const char *command)
{
    if (equal(command, "kcsaninfo")) {
        console_write("KCSAN watchpoints=");
        console_u64(WATCHPOINTS);
        console_write(" skip=");
        console_u64(SKIP);
        console_write(" delay_us=");
        console_u64(DELAY_US);
        console_write(" cpus_seen=");
        console_hex(seen_cpus);
        console_write(" samples=");
        console_u64(samples);
        console_write(" armed=");
        console_u64(armed);
        console_write(" conflicts=");
        console_u64(conflicts);
        console_write(" races=");
        console_u64(races);
        console_write(" unknown_changes=");
        console_u64(unknown_changes);
        console_write(" suppressed=");
        console_u64(suppressed);
        console_write("\n");
        return true;
    }
    if (!equal(command, "kcsantest")) { return false; }
    uint64_t before = races, start = counter(), hz = frequency();
    uintptr_t target = 0;
    unsigned used = 0;
    bool found = false, ran = true;
    while (!found && counter() - start < 60 * hz) {
        if (!race_probe_run(200, &target, &used)) {
            ran = false;
            break;
        }
        found = races > before && last_race_address >= target && last_race_address < target + 8;
    }
    uint64_t elapsed = (counter() - start) * 1000 / hz;
    if (!ran) {
        console_write("FAIL: kcsantest needs secondary CPUs: smpstart and smpirq on first.\n");
    } else {
        console_write(found ? "PASS: kcsantest found the seeded race after " : "FAIL: kcsantest found no race in ");
        console_u64(elapsed);
        console_write(" ms on ");
        console_u64(used);
        console_write(" CPUs.\n");
    }
    return true;
}
#endif
