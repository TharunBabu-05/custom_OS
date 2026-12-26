/* Lockup and hang detection (task 585). See include/lockup.h.
 *
 * Every counter has one writer, the CPU it describes; observers only read
 * them. A checker keeps its own view of each CPU it watches. Reports go
 * straight to the UART with uart_putc, which is safe in interrupt context
 * on every CPU (console_write may also draw on the framebuffer). */
#include "lockup.h"
#ifdef OUROS_LOCKUP
#include "console.h"
#include "cpu.h"
#include "crash.h"
#include "exception.h"
#include "irq.h"
#include "pac.h"
#include "smp.h"
#include "smp_lock.h"

enum { CPUS = SMP_LOCK_SLOTS, BOOT = SMP_LOCK_BOOT, FRAMES = 12, STACK_SPAN = 65536 };
_Static_assert(BOOT == CPUS - 1, "the boot CPU has the last lock slot");

struct lockup_mask lockup_masks[CPUS];
static struct cpu_state {
    uint64_t progress, ticks, last_check;
    uint32_t armed, pending;
    struct lockup_watch self; /* soft: this CPU's own progress */
    struct lockup_watch peer[CPUS]; /* hard: this CPU's view of the others */
    uint64_t soft_reports, hard_reports, recoveries; /* about this CPU */
} cpus[CPUS] __attribute__((aligned(64)));
static bool boot_soft;
static uint32_t report_lock;

static uint64_t load(const uint64_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static void store(uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
static void bump(uint64_t *p) { __atomic_fetch_add(p, 1, __ATOMIC_RELAXED); }
static unsigned cpu_number(unsigned slot) { return slot == BOOT ? 0 : slot + 1; }
static uint64_t ms(uint64_t value) { return timer_frequency() * value / 1000; }
static uint64_t to_ms(uint64_t ticks)
{
    uint64_t hz = timer_frequency();
    return hz ? ticks / hz * 1000 + ticks % hz * 1000 / hz : 0;
}

void lockup_progress(void)
{
    struct cpu_state *me = &cpus[smp_current_slot()];
    store(&me->progress, load(&me->progress) + 1);
}

void lockup_tick(void)
{
    struct cpu_state *me = &cpus[smp_current_slot()];
    store(&me->ticks, load(&me->ticks) + 1);
    __atomic_store_n(&me->pending, 1, __ATOMIC_RELAXED);
}

void lockup_arm(bool armed)
{
    struct cpu_state *me = &cpus[smp_current_slot()];
    store(&me->progress, load(&me->progress) + 1);
    __atomic_store_n(&me->armed, armed, __ATOMIC_RELEASE);
}

bool lockup_soft_scope(bool on)
{
    unsigned slot = smp_current_slot();
    if (slot != BOOT) { return true; }
    bool previous = boot_soft;
    boot_soft = on;
    lockup_progress(); /* a new scope starts fresh evidence */
    return previous;
}

static void put(const char *s)
{
    while (*s) { uart_putc(*s++); }
}
static void put_u64(uint64_t value)
{
    char text[21];
    unsigned n = sizeof(text) - 1;
    text[n] = 0;
    do {
        text[--n] = (char)('0' + value % 10);
        value /= 10;
    } while (value && n);
    put(text + n);
}
static void put_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char text[19] = "0x";
    for (unsigned i = 0; i < 16; ++i) { text[2 + i] = digits[(value >> (60 - 4 * i)) & 15]; }
    text[18] = 0;
    put(text);
}

/* Another CPU's stack may change under the walk: read only mapped Normal
 * memory, and never through the sanitizers (stacks carry redzones). */
__attribute__((no_sanitize_address, no_sanitize_thread)) static bool peek(uint64_t address, uint64_t *out)
{
    if (address & 7) { return false; }
    uint64_t par;
    __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(address) : "memory");
    if ((par & 1) || !((par >> 56) & 0xf0)) { return false; }
    *out = *(volatile const uint64_t *)(uintptr_t)address;
    return true;
}

static const char *function_of(uint64_t pc)
{
    uint64_t delta;
    return crash_kernel_symbol(pc, &delta);
}

/* pc, then lr when the interrupted code is a leaf function that has not
 * saved it (it returns into another function), then the frame records. */
static unsigned walk(uint64_t pc, uint64_t lr, uint64_t fp, uint64_t *pcs)
{
    unsigned count = 0;
    if (pc) { pcs[count++] = pac_strip(pc); }
    lr = pac_strip(lr);
    if (count && lr >= 4 && function_of(lr - 4) && function_of(lr - 4) != function_of(pcs[0])) {
        pcs[count++] = lr - 4;
    }
    for (uint64_t start = fp; count < FRAMES && fp && !(fp & 15) && fp >= start && fp - start <= STACK_SPAN;) {
        uint64_t next, back;
        if (!peek(fp, &next) || !peek(fp + 8, &back)) { break; }
        back = pac_strip(back);
        if (back < 4) { break; }
        if (!count || pcs[count - 1] != back - 4) { pcs[count++] = back - 4; }
        if (next <= fp) { break; }
        fp = next;
    }
    return count;
}

static void trace(const char *label, uint64_t pc, uint64_t lr, uint64_t fp)
{
    uint64_t pcs[FRAMES];
    unsigned count = walk(pc, lr, fp, pcs);
    if (label) {
        put("LOCKUP:   ");
        put(label);
        put("\n");
    }
    for (unsigned i = 0; i < count; ++i) {
        uint64_t delta;
        const char *name = crash_kernel_symbol(pcs[i], &delta);
        put("LOCKUP:   #");
        put_u64(i);
        put(" ");
        put_hex(pcs[i]);
        if (name) {
            put(" ");
            put(name);
            put("+");
            put_hex(delta);
        }
        put("\n");
    }
}

/* Serialize reports from several CPUs; never wait long for a stuck one. */
static void report_begin(void)
{
    uint64_t start = timer_ticks(), limit = ms(20);
    while (__atomic_exchange_n(&report_lock, 1, __ATOMIC_ACQUIRE) && timer_ticks() - start < limit) {
        __asm__ volatile("yield");
    }
    put("\n");
}
static void report_end(void) { __atomic_store_n(&report_lock, 0, __ATOMIC_RELEASE); }

static void report_recovered(unsigned slot, uint64_t stuck)
{
    bump(&cpus[slot].recoveries);
    report_begin();
    put("LOCKUP: cpu=");
    put_u64(cpu_number(slot));
    put(" recovered after ");
    put_u64(to_ms(stuck));
    put(" ms\n");
    report_end();
}

static void report_soft(unsigned slot, const struct exception_frame *f, uint64_t stuck)
{
    bump(&cpus[slot].soft_reports);
    report_begin();
    put("LOCKUP: soft cpu=");
    put_u64(cpu_number(slot));
    put(" stuck_ms=");
    put_u64(to_ms(stuck));
    put(" pc=");
    put_hex(f->elr);
    put(" no scheduling while taking timer interrupts\n");
    trace(NULL, f->elr, f->x[30], f->x[29]);
    report_end();
}

static void report_hard(unsigned slot, unsigned observer, uint64_t stuck)
{
    const struct lockup_mask *m = &lockup_masks[slot];
    uint64_t pc = load(&m->pc), fp = load(&m->fp), vector = load(&m->vector), elr = load(&m->elr);
    uint64_t last_pc = load(&m->last_pc), last_fp = load(&m->last_fp);
    bump(&cpus[slot].hard_reports);
    report_begin();
    put("LOCKUP: hard cpu=");
    put_u64(cpu_number(slot));
    put(" stuck_ms=");
    put_u64(to_ms(stuck));
    put(" seen_by=cpu");
    put_u64(cpu_number(observer));
    put(" no timer interrupt or progress\n");
    if (pc && vector) {
        put("LOCKUP:   masked by exception vector=");
        put_u64(vector);
        put(" elr=");
        put_hex(elr);
        put("\n");
        trace(NULL, pc, 0, fp);
    } else if (pc) {
        trace("masked by irq_save from:", pc, 0, fp);
    } else {
        put("LOCKUP:   no interrupt mask record\n");
    }
    if (last_pc && last_pc != pc) { trace("last irq_save from:", last_pc, 0, last_fp); }
    report_end();
}

static void check_peer(unsigned observer, unsigned slot, uint64_t now)
{
    struct cpu_state *target = &cpus[slot];
    struct lockup_watch *view = &cpus[observer].peer[slot];
    if (!__atomic_load_n(&target->armed, __ATOMIC_ACQUIRE)) {
        lockup_watch_reset(view);
        return;
    }
    uint64_t stuck, value = load(&target->progress) + load(&target->ticks);
    enum lockup_verdict verdict = lockup_observe(view, value, now, ms(LOCKUP_HARD_MS), ms(LOCKUP_HARD_GAP_MS), &stuck);
    if (verdict == LOCKUP_STUCK) { report_hard(slot, observer, stuck); }
    if (verdict == LOCKUP_RECOVERED) { report_recovered(slot, stuck); }
}

void lockup_interrupt(const struct exception_frame *f)
{
    unsigned slot = smp_current_slot();
    struct cpu_state *me = &cpus[slot];
    if (!__atomic_load_n(&me->pending, __ATOMIC_RELAXED)) { return; }
    __atomic_store_n(&me->pending, 0, __ATOMIC_RELAXED);
    uint64_t now = timer_ticks();
    if (me->last_check && now - me->last_check < ms(LOCKUP_CHECK_MS)) { return; }
    me->last_check = now;
    if (__atomic_load_n(&me->armed, __ATOMIC_ACQUIRE) && (slot != BOOT || boot_soft)) {
        uint64_t stuck;
        enum lockup_verdict verdict =
            lockup_observe(&me->self, load(&me->progress), now, ms(LOCKUP_SOFT_MS), ms(LOCKUP_SOFT_GAP_MS), &stuck);
        if (verdict == LOCKUP_STUCK) { report_soft(slot, f, stuck); }
        if (verdict == LOCKUP_RECOVERED) { report_recovered(slot, stuck); }
    } else if (!me->self.reported) {
        lockup_watch_reset(&me->self);
    }
    if (slot == BOOT) {
        for (unsigned i = 0; i < BOOT; ++i) { check_peer(slot, i, now); }
        return;
    }
    /* The lowest armed worker watches the boot CPU. */
    for (unsigned i = 0; i < slot; ++i) {
        if (__atomic_load_n(&cpus[i].armed, __ATOMIC_ACQUIRE)) {
            lockup_watch_reset(&me->peer[BOOT]);
            return;
        }
    }
    check_peer(slot, BOOT, now);
}

#ifdef OUROS_SELFTESTS
/* Seeded hangs for `lockuptest`. Each spins until a deadline, without any
 * progress: with interrupts on (soft) or masked (hard). */
static __attribute__((noinline)) void lockup_probe_soft(uint64_t until)
{
    while (timer_ticks() < until) { __asm__ volatile("yield" ::: "memory"); }
}
static __attribute__((noinline)) void lockup_probe_hard(uint64_t until)
{
    uint64_t flags = irq_save();
    while (timer_ticks() < until) { __asm__ volatile("yield" ::: "memory"); }
    irq_restore(flags);
}
struct probe_job {
    uint64_t until;
    bool hard;
    uint32_t done;
};
static void probe_lane(unsigned slot, void *context)
{
    (void)slot;
    struct probe_job *job = context;
    if (job->hard) {
        lockup_probe_hard(job->until);
    } else {
        lockup_probe_soft(job->until);
    }
    __atomic_store_n(&job->done, 1, __ATOMIC_RELEASE);
}
/* The boot CPU waits with interrupts on, so it can watch the worker. */
static void probe_wait(void *context)
{
    struct probe_job *job = context;
    uint64_t limit = job->until + ms(5000);
    while (!__atomic_load_n(&job->done, __ATOMIC_ACQUIRE) && timer_ticks() < limit) {
        __asm__ volatile("yield" ::: "memory");
    }
    uint64_t settle = timer_ticks() + ms(100);
    while (timer_ticks() < settle) { __asm__ volatile("yield" ::: "memory"); }
}

static unsigned armed_workers(void)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < BOOT; ++i) {
        if (__atomic_load_n(&cpus[i].armed, __ATOMIC_ACQUIRE)) { mask |= 1u << i; }
    }
    return mask;
}

static void lockup_test(bool hard, unsigned cpu)
{
    uint64_t flags = irq_save();
    irq_restore(flags);
    if ((flags & 0x80) || !__atomic_load_n(&cpus[BOOT].armed, __ATOMIC_ACQUIRE)) {
        console_write("lockuptest needs timerstart with CPU interrupts on.\n");
        return;
    }
    uint64_t length = ms(hard ? LOCKUP_HARD_MS + 1500 : LOCKUP_SOFT_MS + 1000);
    if (!cpu) {
        if (hard && !armed_workers()) {
            console_write("lockuptest hard 0 needs a worker CPU to watch it: smpstart, smpirq on.\n");
            return;
        }
        console_write(
            hard ? "lockuptest: boot CPU spins with interrupts masked.\n"
                 : "lockuptest: boot CPU spins without scheduling.\n");
        if (hard) {
            lockup_probe_hard(timer_ticks() + length);
        } else {
            bool scope = lockup_soft_scope(true);
            lockup_probe_soft(timer_ticks() + length);
            (void)lockup_soft_scope(scope);
        }
        console_write("lockuptest: boot CPU released.\n");
        return;
    }
    unsigned mask = 0, slot = cpu - 1;
    (void)smp_hv_workers(&mask);
    if (cpu > BOOT || !(mask & armed_workers() & (1u << slot))) {
        console_write("lockuptest: that CPU is not a routed worker. Use smpstart and smpirq on.\n");
        return;
    }
    console_write(
        hard ? "lockuptest: worker spins with interrupts masked.\n" : "lockuptest: worker spins without scheduling.\n");
    static struct probe_job job;
    job = (struct probe_job){.until = timer_ticks() + length, .hard = hard};
    const smp_hv_fn lanes[1] = {probe_lane};
    void *const contexts[1] = {&job};
    smp_hv_round(lanes, contexts, 1u << slot, probe_wait, &job);
    console_write("lockuptest: worker released.\n");
}
#endif

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void lockup_info(void)
{
    console_write("Lockup detector: soft_ms=");
    console_u64(LOCKUP_SOFT_MS);
    console_write(" hard_ms=");
    console_u64(LOCKUP_HARD_MS);
    console_write(" watchdog_ms=");
    console_u64(LOCKUP_WATCHDOG_MS);
    console_write(" boot_soft_scope=");
    console_write(boot_soft ? "on" : "off");
    console_write("\n");
    for (unsigned n = 0; n < CPUS; ++n) {
        unsigned slot = n ? n - 1 : BOOT;
        const struct cpu_state *s = &cpus[slot];
        console_write("CPU ");
        console_u64(n);
        console_write(" armed=");
        console_u64(__atomic_load_n(&s->armed, __ATOMIC_ACQUIRE));
        console_write(" progress=");
        console_u64(load(&s->progress));
        console_write(" ticks=");
        console_u64(load(&s->ticks));
        console_write(" soft_reports=");
        console_u64(load(&s->soft_reports));
        console_write(" hard_reports=");
        console_u64(load(&s->hard_reports));
        console_write(" recoveries=");
        console_u64(load(&s->recoveries));
        console_write("\n");
    }
}

bool lockup_command(const char *line)
{
    if (same(line, "lockupinfo")) {
        lockup_info();
        return true;
    }
#ifdef OUROS_SELFTESTS
    static const char prefix[] = "lockuptest ";
    for (unsigned i = 0; prefix[i]; ++i) {
        if (line[i] != prefix[i]) { return false; }
    }
    const char *rest = line + sizeof(prefix) - 1;
    bool hard = rest[0] == 'h' && rest[1] == 'a' && rest[2] == 'r' && rest[3] == 'd';
    bool soft = rest[0] == 's' && rest[1] == 'o' && rest[2] == 'f' && rest[3] == 't';
    rest += 4;
    unsigned cpu = 0;
    if ((!hard && !soft) || (*rest && *rest != ' ')) {
        console_write("Usage: lockuptest soft|hard [cpu]\n");
        return true;
    }
    if (*rest == ' ') {
        ++rest;
        if (*rest < '0' || *rest > '9' || rest[1]) {
            console_write("Usage: lockuptest soft|hard [cpu]\n");
            return true;
        }
        cpu = (unsigned)(*rest - '0');
    }
    lockup_test(hard, cpu);
    return true;
#else
    return false;
#endif
}
#endif
