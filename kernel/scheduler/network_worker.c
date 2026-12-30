#include "network_worker.h"
#include "ntp_client.h"
#include "task.h"
#include "mmu.h"
#include "irq.h"
#include "cpu.h"
#include "crypto.h"
#include "memory.h"
#include "process.h"

enum worker_state { WORKER_IDLE, WORKER_RUNNING, WORKER_WAITING, WORKER_DONE };
struct network_worker {
    enum worker_state state;
    struct task_context caller, context;
    void (*entry)(void *);
    void *argument;
    uint64_t (*deadline)(void);
    uint64_t entry_flags, last_poll, wake_at;
    bool stopping, kicked;
};
static struct network_worker workers[NETWORK_WORKER_COUNT], *running;
static uint64_t dma_page;
static bool dma_owned;
_Static_assert(NETWORK_STACK_SLOT + NETWORK_WORKER_COUNT == TASK_STACK_COUNT, "network worker stacks");

static unsigned char *stack(const struct network_worker *w)
{ return task_stacks[NETWORK_STACK_SLOT + (w - workers)] + TASK_GUARD_BYTES; }

static void check_stack(const struct network_worker *w)
{
    const unsigned char *p = stack(w);
    uintptr_t low = (uintptr_t)p, sp = w->context.sp;
    bool valid = !(sp & 15) && sp >= low + 64 && sp <= low + TASK_STACK_BYTES;
    for (unsigned i = 0; i < 64; ++i) { valid = valid && p[i] == 0x6d; }
    if (!valid) {
        irq_fatal_stop();
        cpu_halt();
    }
}
static void resume(struct network_worker *w)
{
    uint64_t flags = irq_save();
    check_stack(w);
    w->state = WORKER_RUNNING;
    running = w;
    task_context_switch(&w->caller, &w->context);
    running = NULL;
    check_stack(w);
    if (w->state == WORKER_DONE) {
        crypto_wipe(stack(w), TASK_STACK_BYTES);
        crypto_wipe(w, sizeof(*w));
    }
    irq_restore(flags);
}
static void enter(void)
{
    struct network_worker *w = running;
    irq_restore(w->entry_flags);
    w->entry(w->argument);
    (void)irq_save();
    w->state = WORKER_DONE;
    task_context_switch(&w->context, &w->caller);
    cpu_halt();
}
bool network_worker_start_on(enum network_worker_slot slot, void (*run)(void *), void *argument)
{
    if ((unsigned)slot >= NETWORK_WORKER_COUNT || running || !run) { return false; }
    struct network_worker *w = &workers[slot];
    unsigned char *base = stack(w);
    if (w->state != WORKER_IDLE || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running() ||
        !timer_frequency() || mmu_dma_buffer((uintptr_t)(base - TASK_GUARD_BYTES), TASK_GUARD_BYTES) ||
        !mmu_dma_buffer((uintptr_t)base, TASK_STACK_BYTES)) {
        return false;
    }
    uint64_t flags = irq_save();
    irq_restore(flags);
    if (ARCH_IRQ_MASKED(flags)) { return false; }
    for (unsigned i = 0; i < 64; ++i) { base[i] = 0x6d; }
    w->context = (struct task_context){.sp = (uintptr_t)base + TASK_STACK_BYTES};
#ifdef OUROS_DEBUG_MEMORY
    task_seed_guard(&w->context);
#endif
    arch_task_context_entry(&w->context, (uintptr_t)enter);
    w->entry = run;
    w->argument = argument;
    w->entry_flags = flags;
    w->last_poll = timer_ticks();
    resume(w);
    return true;
}
bool network_worker_start(void (*run)(void *), void *argument)
{ return network_worker_start_on(NETWORK_WORKER_DEFAULT, run, argument); }

bool network_worker_active_on(enum network_worker_slot slot)
{ return (unsigned)slot < NETWORK_WORKER_COUNT && workers[slot].state != WORKER_IDLE; }

bool network_worker_active(void)
{
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        if (network_worker_active_on(slot)) { return true; }
    }
    return false;
}
bool network_worker_pause_until(uint64_t (*deadline)(void))
{
    struct network_worker *w = running;
    if (!w || w->state != WORKER_RUNNING || w->stopping) { return false; }
    uint64_t flags = irq_save();
    w->deadline = deadline;
    w->wake_at = deadline ? deadline() : 0;
    w->state = WORKER_WAITING;
    task_context_switch(&w->context, &w->caller);
    irq_restore(flags);
    return !w->stopping;
}
bool network_worker_pause(void) { return network_worker_pause_until(0); }

bool network_worker_polling(void)
{
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        const struct network_worker *w = &workers[slot];
        if (w->state == WORKER_RUNNING || (w->state == WORKER_WAITING && !w->wake_at)) { return true; }
    }
    return false;
}

static uint64_t worker_deadline(const struct network_worker *w, uint64_t now)
{
    /* A syscall can queue more work while the worker is parked. Keep the
     * original deadline as a backstop and move earlier when needed. */
    uint64_t current = w->deadline();
    if (!current) { return now; }
    return current < w->wake_at ? current : w->wake_at;
}

uint64_t network_worker_deadline(void)
{
    uint64_t deadline = 0;
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        const struct network_worker *w = &workers[slot];
        if (w->state != WORKER_WAITING || !w->wake_at) { continue; }
        uint64_t now = timer_ticks();
        if (__atomic_load_n(&w->kicked, __ATOMIC_ACQUIRE)) { return now; }
        uint64_t at = worker_deadline(w, now);
        if (!deadline || at < deadline) { deadline = at; }
    }
    return deadline;
}

static bool due(const struct network_worker *w, uint64_t now, uint64_t interval)
{
    return w->state == WORKER_WAITING &&
        (__atomic_load_n(&w->kicked, __ATOMIC_ACQUIRE) ||
         (w->wake_at ? now >= worker_deadline(w, now) : now - w->last_poll >= interval));
}

void network_worker_kick(enum network_worker_slot slot)
{
    if ((unsigned)slot < NETWORK_WORKER_COUNT) { __atomic_store_n(&workers[slot].kicked, true, __ATOMIC_RELEASE); }
}

void network_worker_kick_all(void)
{
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        if (workers[slot].state == WORKER_WAITING) { __atomic_store_n(&workers[slot].kicked, true, __ATOMIC_RELEASE); }
    }
}

bool network_worker_kicked(void)
{
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        if (workers[slot].state == WORKER_WAITING && __atomic_load_n(&workers[slot].kicked, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

bool network_worker_due(void)
{
    uint64_t now = timer_ticks(), interval = timer_frequency() / 100;
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        if (due(&workers[slot], now, interval)) { return true; }
    }
    return false;
}
void network_worker_service(void)
{
    if (running) { return; }
    /* NTP sends before the workers run, so a request leaves at once, and
     * reads after them, so a reply's arrival time is taken promptly. */
    ntp_client_service();
    uint64_t now = timer_ticks(), interval = timer_frequency() / 100;
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) {
        struct network_worker *w = &workers[slot];
        if (due(w, now, interval)) {
            w->last_poll = now;
            (void)__atomic_exchange_n(&w->kicked, false, __ATOMIC_ACQ_REL);
            resume(w);
        }
    }
    ntp_client_service();
}
bool network_worker_stop_on(enum network_worker_slot slot)
{
    if ((unsigned)slot >= NETWORK_WORKER_COUNT || running) { return false; }
    struct network_worker *w = &workers[slot];
    if (w->state == WORKER_IDLE) { return true; }
    if (w->state != WORKER_WAITING) { return false; }
    w->stopping = true;
    resume(w);
    return w->state == WORKER_IDLE;
}
bool network_worker_stop(void)
{
    bool stopped = true;
    for (unsigned slot = 0; slot < NETWORK_WORKER_COUNT; ++slot) { stopped &= network_worker_stop_on(slot); }
    return stopped;
}

bool network_worker_dma_alloc(struct memory_range window, uint64_t *physical)
{
    if (running || dma_owned || !page_pool_alloc(PAGE_POOL_DMA, 1, window, physical)) { return false; }
    dma_page = *physical;
    dma_owned = true;
    return true;
}

bool network_worker_dma_free(uint64_t physical)
{
    if (!dma_owned || dma_page != physical || !page_free(physical)) { return false; }
    dma_owned = false;
    return true;
}

unsigned network_worker_dma_pages(void) { return dma_owned; }

static void test_entry(void *context)
{
    unsigned *stage = context;
    volatile unsigned marker = 0x2741;
    *stage = 1;
    while (network_worker_pause()) {
        if (marker != 0x2741) {
            *stage = 0;
            return;
        }
        ++*stage;
    }
    *stage = marker == 0x2741 ? UINT32_MAX : 0;
}
bool network_worker_test(bool with_user)
{
    unsigned stage = 0;
    if (!network_worker_start(test_entry, &stage)) { return false; }
    bool suspended = stage == 1 && network_worker_active();
    bool user_ok = true;
    if (with_user) {
        struct app_args args;
        user_ok = app_args_parse("/boot/SPIN.ELF", &args) && process_terminal(&args, 1) == 1;
    } else {
        uint64_t start = timer_ticks();
        while (stage == 1 && timer_ticks() - start < timer_frequency() / 5) { network_worker_service(); }
    }
    bool resumed = with_user ? stage >= 10 : stage == 2;
    bool stopped = network_worker_stop();
    return suspended && user_ok && resumed && stopped && stage == UINT32_MAX && !network_worker_active();
}

static void cleanup_test_entry(void *context)
{
    uint64_t physical = *(const uint64_t *)context;
    (void)network_worker_pause();
    (void)network_worker_dma_free(physical);
}

bool network_worker_cleanup_test(void)
{
    struct app_args args;
    uint64_t physical;
    if (!app_args_parse("/boot/SLEEP.ELF 250", &args) ||
        !network_worker_dma_alloc((struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical)) {
        return false;
    }
    if (!network_worker_start(cleanup_test_entry, &physical)) {
        (void)network_worker_dma_free(physical);
        return false;
    }
    bool success = process_exec(&args) == 0;
    bool released = !network_worker_active() && !network_worker_dma_pages();
    (void)network_worker_stop();
    return success && released;
}
