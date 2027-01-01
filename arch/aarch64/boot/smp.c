#include "arm_platform.h"
#include "app_args.h"
#include "console.h"
#include "cpu.h"
#include "exception.h"
#include "gic.h"
#include "heap.h"
#include "irq.h"
#include "cpu_idle.h"
#include "mmu.h"
#include "process.h"
#include "smp.h"
#include "flight.h"
#include "lockup.h"
#include "smp_lock.h"
#include "smp_memory.h"

enum worker_phase { STARTING, READY, PARKED, FAULT_PARKED, STOPPING, FAULTED, BAD_MMU, OFF_RETURNED };
enum { PSCI_ON = 0, PSCI_OFF = 1, PSCI_PENDING = 2, MAX_ROUNDS = 1024, QUEUE_LIMIT = 256, QUEUE_DEFAULT = 64 };
enum { IPI_PING, IPI_TLB, IPI_MAP, IPI_SHIFT = 3 };
_Static_assert(IPI_MAP + MMU_SMP_RESTORE < (1u << IPI_SHIFT), "IPI operation fits in request");
#define STOP_REQUEST UINT64_MAX
#define FAULT_REQUEST (UINT64_MAX - 1)
#define PARK_REQUEST (UINT64_MAX - 2)
#define RESUME_REQUEST (UINT64_MAX - 3)
#define CANCEL_BIT (1ULL << 63)
#define ROUTE_BIT (1ULL << 62)
#define QUEUE_BIT (1ULL << 61)
#define MEMORY_BIT (1ULL << 60)
#define USER_BIT (1ULL << 59)
#define HV_BIT (1ULL << 58)
#define MAX_SEQUENCE ((HV_BIT >> 1) - 1)
#define STACK_CANARY 0x6f75726f73736d70ULL
/* A secondary CPU's stack. The whole-kernel sanitizer's stack redzones
 * (task 565, -DebugMemory) need more than one page. */
#ifdef OUROS_KASAN_FULL
#define STACK_BYTES (4 * PAGE_SIZE)
static bool stack_alloc(uint64_t *page) { return page_alloc_run(STACK_BYTES / PAGE_SIZE, page); }
static bool stack_free(uint64_t page) { return page_free_run(page, STACK_BYTES / PAGE_SIZE); }
#else
#define STACK_BYTES PAGE_SIZE
static bool stack_alloc(uint64_t *page) { return page_alloc(page); }
static bool stack_free(uint64_t page) { return page_free(page); }
#endif
#define CPU_LIFECYCLE_CODE __attribute__((section(".text.cpu_lifecycle")))

struct smp_worker {
    uint64_t stack_top, affinity; /* Consumed by the physical entry stub. */
    uint64_t phase, entry_el;
    uint64_t request, reply, seed, result, job_ticks;
    uint64_t esr, pc;
    uint64_t launches, verified, resumes;
    uint64_t queue_jobs;
    uint64_t irq_state, ipi_request, ipi_reply, ipi_count, tlb_count, ipi_token, ipi_verified;
    uint64_t timer_local, timer_arms, timer_expiries, timer_cancels, timer_watchdogs;
    struct gic_sgi_route route;
    struct gic_ppi_route timer_route;
    int32_t off_status;
    unsigned rounds;
    bool retained;
} __attribute__((aligned(SMP_WORKER_SIZE)));
_Static_assert(
    sizeof(struct smp_worker) == SMP_WORKER_SIZE && offsetof(struct smp_worker, stack_top) == 0 &&
        offsetof(struct smp_worker, affinity) == 8,
    "secondary entry layout");

struct smp_worker smp_workers[SMP_WORKER_LIMIT];

unsigned smp_current_slot(void)
{
    const struct smp_worker *worker = smp_current_worker();
    return worker ? (unsigned)(worker - smp_workers) : SMP_LOCK_BOOT;
}

static unsigned worker_count;
static enum psci_conduit conduit;

bool smp_idle_suspend(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
    if (conduit != PSCI_NONE && psci_call(conduit, PSCI_CPU_SUSPEND, 0) == 0) { return true; }
    cpu_idle_set_suspend(false); /* refused: use WFI from now on */
    return false;
}
static unsigned spi_next_worker;
static uint64_t sequence;
static unsigned batch_mask;
static bool batch_queue, queue_unverified;
static struct {
    struct smp_lock lock;
    unsigned total, next;
    uint8_t owners[QUEUE_LIMIT];
    uint64_t results[QUEUE_LIMIT];
} queue;
static const struct gic_state *ipi_controller;
static uint8_t ipi_source;
static uint64_t ipi_sequence;
static bool ipi_blocked;
static uint64_t user_sequence;
static unsigned user_pending;
static bool user_storage_round, user_tickless_wait;
static uint64_t storage_round_completions;
static uint64_t user_request, user_retry, user_timer_grace, user_cut;
static struct {
    struct smp_user_slice *slice;
    uint64_t kernel_root, request, interrupt, cancel;
} user_jobs[SMP_WORKER_LIMIT];
static uint64_t hv_sequence;
static unsigned hv_pending;
static struct {
    smp_hv_fn fn;
    void *context;
} hv_jobs[SMP_WORKER_LIMIT];
static struct worker_spi {
    uint64_t intid, received, errors;
    bool (*ack)(void *);
    void *context;
    bool recurring;
} worker_spis[SMP_WORKER_LIMIT];
enum { IRQ_RESTORE_FAILED = 256, IRQ_SETUP_FAILED, IRQ_HANDLER_FAILED };
extern unsigned char smp_secondary_entry[];
extern void smp_test_break(void);
extern unsigned char process_arch_return[];

static uint64_t acquire(const uint64_t *value) { return __atomic_load_n(value, __ATOMIC_ACQUIRE); }
/* A slice that ended well before its quantum or deadline handed a call to
 * the broker (or faulted), so its lane is idle until the round ends. */
static bool ended_early(const struct smp_user_slice *s)
{
    uint64_t end = acquire(&s->end);
    return end && end + timer_frequency() / 10000 < smp_slice_deadline(s, s->begin);
}
void smp_user_cut(uint64_t at)
{
    if (!user_cut || at < user_cut) { user_cut = at; }
}
void smp_user_console_wake(void)
{
    if (!user_tickless_wait) { return; }
    smp_user_cut(timer_ticks());
    smp_user_kick();
}
static void publish(uint64_t *value, uint64_t next) { __atomic_store_n(value, next, __ATOMIC_RELEASE); }
static unsigned sleeping_targets[SMP_WORKER_LIMIT];
static void wake_workers(void)
{
    __asm__ volatile("dsb sy; sev" ::: "memory");
    unsigned targets = 0;
    for (unsigned i = 0; i < SMP_WORKER_LIMIT; ++i) {
        targets |= __atomic_load_n(&sleeping_targets[i], __ATOMIC_ACQUIRE);
    }
    if (targets && ipi_controller) { (void)gic_sgi_send(ipi_controller, (uint8_t)targets); }
}

static bool target_mask(uint64_t state) { return state && state < IRQ_RESTORE_FAILED; }

static bool ipi_operation(unsigned op)
{
    if (op == IPI_PING) { return true; }
    if (op == IPI_TLB) {
        __asm__ volatile("dsb sy; tlbi vmalle1; dsb sy; isb" ::: "memory");
        return true;
    }
    return mmu_smp_observe(op - IPI_MAP);
}

static __attribute__((noinline)) bool worker_irq_off(struct smp_worker *w)
{
    (void)irq_save();
    lockup_arm(false);
    timer_local_control(0);
    publish(&w->timer_local, 0);
    bool clean = gic_worker_timer_close(ipi_controller, &w->timer_route);
    clean = mmu_smp_restore() && clean;
    if (w->route.saved) { clean = gic_sgi_close(ipi_controller, &w->route) && clean; }
    publish(&w->irq_state, clean ? 0 : IRQ_RESTORE_FAILED);
    return clean;
}

static void worker_irq_config(struct smp_worker *w, bool enable)
{
    if (!enable) {
        (void)worker_irq_off(w);
        return;
    }
    if (gic_sgi_open(ipi_controller, &w->route)) {
        bool local = gic_worker_timer_open(ipi_controller, &w->timer_route);
        if (!local && w->timer_route.saved) {
            (void)worker_irq_off(w);
            return;
        }
        publish(&w->timer_local, local);
        lockup_arm(local);
        publish(&w->irq_state, w->route.target);
        irq_restore(0);
    } else {
        publish(&w->irq_state, w->route.saved ? IRQ_RESTORE_FAILED : IRQ_SETUP_FAILED);
    }
}

static bool worker_timer_irq(const struct smp_worker *w, uint32_t token)
{ return acquire(&w->timer_local) && (token & 1023u) == ipi_controller->description.timer_irq; }

static bool worker_irq_take(const struct smp_worker *w, uint32_t *token, bool *expired, bool *peripheral)
{
    *expired = false;
    *peripheral = false;
    if (!gic_worker_ack(ipi_controller, token)) { return false; }
    unsigned id = *token & 1023u;
    if (id < 1020 && flight_active()) { flight_record(FLIGHT_IRQ, timer_ticks(), id, 0, 0); }
    struct worker_spi *spi = &worker_spis[w - smp_workers];
    if (id >= 32 && id == acquire(&spi->intid)) {
        *peripheral = true;
        uint64_t received = acquire(&spi->received);
        bool acked = (spi->recurring || !received) && spi->ack(spi->context);
        bool masked = acked || gic_worker_mask_spi(ipi_controller, id);
        bool retired = gic_worker_eoi(ipi_controller, *token);
        if (!acked || !retired) { publish(&spi->errors, acquire(&spi->errors) + 1); }
        publish(&spi->received, received + 1);
        return masked && retired;
    }
    if (worker_timer_irq(w, *token) && (timer_local_status() & 5) == 5) {
        timer_local_control(0);
        *expired = true;
    }
    return gic_worker_eoi(ipi_controller, *token);
}

/* Lockup detection (task 585): outside user slices a worker with a local
 * timer keeps a watchdog deadline armed, also while idle, so it takes timer
 * interrupts that check itself and the boot CPU. */
static void worker_watchdog(const struct smp_worker *w)
{
#ifdef OUROS_LOCKUP
    if (acquire(&w->timer_local) && !(timer_local_status() & 1)) {
        timer_local_deadline(timer_ticks() + timer_frequency() * LOCKUP_WATCHDOG_MS / 1000);
        timer_local_control(1);
    }
#else
    (void)w;
#endif
}

static __attribute__((noinline)) void worker_ipi(struct smp_worker *w, struct exception_frame *f)
{
    uint32_t token;
    bool expired, peripheral;
    if (worker_irq_take(w, &token, &expired, &peripheral)) {
        unsigned id = token & 1023u;
        if (expired) {
            lockup_tick();
            lockup_interrupt(f);
            worker_watchdog(w);
        }
        if (peripheral || id >= 1020 || worker_timer_irq(w, token)) { return; }
        if (id == GIC_WORK_SGI && (1u << ((token >> 10) & 7)) == ipi_source) {
            uint64_t request = acquire(&w->ipi_request);
            if (request != acquire(&w->ipi_reply)) {
                unsigned op = request & ((1u << IPI_SHIFT) - 1);
                bool verified = ipi_operation(op);
                if (verified && (op == IPI_TLB || op == IPI_MAP + MMU_SMP_UNMAPPED)) {
                    publish(&w->tlb_count, acquire(&w->tlb_count) + 1);
                }
                publish(&w->ipi_verified, verified);
                publish(&w->ipi_token, token);
                publish(&w->ipi_count, acquire(&w->ipi_count) + 1);
                publish(&w->ipi_reply, request);
            }
            return;
        }
    }
    f->spsr |= 0x80;
    if (worker_irq_off(w)) { publish(&w->irq_state, IRQ_HANDLER_FAILED); }
}

static uint64_t checksum(uint64_t input)
{
    for (uint64_t i = 0; i < 512; ++i) { input = (input ^ i) * 1099511628211ULL; }
    return input;
}

static _Noreturn CPU_LIFECYCLE_CODE void worker_poweroff(struct smp_worker *w, enum worker_phase phase)
{
    lockup_arm(false);
    publish(&w->phase, phase);
    cpu_idle_stop((unsigned)(w - smp_workers) + 1);
    if (w->route.saved || w->timer_route.saved) { (void)worker_irq_off(w); }
    __asm__ volatile("dsb sy" ::: "memory");
    w->off_status = psci_call(conduit, PSCI_CPU_OFF, 0);
    publish(&w->phase, OFF_RETURNED);
    cpu_halt();
    __builtin_unreachable();
}

CPU_LIFECYCLE_CODE void smp_worker_exception(struct smp_worker *w, struct exception_frame *f)
{
    if (f->vector == 5 && target_mask(acquire(&w->irq_state))) {
        worker_ipi(w, f);
        return;
    }
    unsigned slot = (unsigned)(w - smp_workers);
    uint64_t request = acquire(&user_jobs[slot].request);
    if (request && (f->spsr & 15) == 0 && (f->vector == 8 || f->vector == 9)) {
        struct smp_user_slice *slice = user_jobs[slot].slice;
        if (acquire(&user_jobs[slot].cancel) != request && process_slice_syscall(slice, f)) { return; }
        bool irq_ok = true, expired = false;
        bool local = acquire(&w->timer_local);
        if (f->vector == 9) {
            uint32_t token;
            bool peripheral;
            irq_ok = worker_irq_take(w, &token, &expired, &peripheral);
            if (irq_ok && (peripheral || (token & 1023) >= 1020)) { return; }
            if (irq_ok && worker_timer_irq(w, token)) {
                if (!expired) { return; }
            } else {
                irq_ok = irq_ok && (token & 1023) == GIC_WORK_SGI && (1u << ((token >> 10) & 7)) == ipi_source;
                if (irq_ok && acquire(&user_jobs[slot].interrupt) != request) { return; }
                if (irq_ok && local) { ++w->timer_watchdogs; }
            }
            slice->deadline_hit = irq_ok && slice->deadline && slice->deadline < slice->begin + slice->quantum;
        }
        if (local) {
            if (expired) {
                ++w->timer_expiries;
            } else {
                timer_local_control(0);
                ++w->timer_cancels;
            }
        }
        slice->end = timer_ticks();
        slice->irq_ok = irq_ok;
        __asm__ volatile("mrs %0, sp_el0; mrs %1, tpidr_el0" : "=r"(slice->stack), "=r"(slice->thread_pointer));
        *slice->frame = *f;
        mmu_switch_context(user_jobs[slot].kernel_root);
        f->elr = (uintptr_t)process_arch_return;
        f->spsr = mmu_kernel_return_pstate();
        return;
    }
    if (acquire(&w->phase) >= STOPPING) {
        cpu_halt();
        __builtin_unreachable();
    }
    w->esr = f->esr;
    w->pc = f->elr;
    if (f->vector == 4 && f->esr == 0xf2000041ULL && f->elr == (uintptr_t)smp_test_break &&
        acquire(&w->request) == FAULT_REQUEST) {
        f->elr += 4;
        return;
    }
    worker_poweroff(w, FAULTED);
}

static void execute_user(struct smp_worker *w, uint64_t request)
{
    unsigned slot = (unsigned)(w - smp_workers);
    uint64_t flags = irq_save();
    struct smp_user_slice *slice = user_jobs[slot].slice;
    if (acquire(&user_jobs[slot].cancel) == request) {
        slice->begin = slice->end = timer_ticks();
        slice->irq_ok = false;
        irq_restore(flags);
        publish(&w->reply, request);
        return;
    }
    publish(&user_jobs[slot].request, request);
    mmu_switch_context(slice->ttbr0);
    uint64_t begin = timer_ticks();
    if (flight_active()) { flight_record(FLIGHT_SWITCH, begin, 0, slice->pid, 0); }
    if (acquire(&w->timer_local)) {
        timer_local_deadline(smp_slice_deadline(slice, begin));
        timer_local_control(1);
        ++w->timer_arms;
    }
    publish(&slice->begin, begin);
    process_slice_fp_enter(slice);
    arch_enter_user(slice->frame, slice->stack, slice->thread_pointer, slice->kernel_stack);
    process_slice_fp_exit(slice);
    publish(&user_jobs[slot].request, 0);
    irq_restore(flags);
    bool early = acquire(&user_jobs[slot].interrupt) != request && ended_early(slice);
    bool signal_waiter = slice->tickless;
    publish(&w->reply, request);
    if (signal_waiter) { __asm__ volatile("dsb ishst; sev" ::: "memory"); }
    /* Tell the boot CPU, which may be running its own slice (task 582). */
    if (early && ipi_controller && ipi_source) { (void)gic_sgi_send(ipi_controller, ipi_source); }
}

static void execute_hv(struct smp_worker *w, uint64_t request)
{
    unsigned slot = (unsigned)(w - smp_workers);
    smp_hv_fn fn = hv_jobs[slot].fn;
    void *context = hv_jobs[slot].context;
    if (fn) { fn(slot, context); }
    publish(&w->reply, request);
}

static void execute_checksum(struct smp_worker *w, uint64_t request)
{
    uint64_t start = timer_ticks(), result = w->seed;
    unsigned rounds = w->rounds;
    for (unsigned i = 0; i < rounds; ++i) {
        result = checksum(result);
        if (acquire(&w->request) != request) { return; }
    }
    w->result = result;
    w->job_ticks = timer_ticks() - start;
    publish(&w->reply, request);
}

static bool lock_wait_test(unsigned slot)
{
    uint64_t start = timer_ticks(), budget = timer_frequency() / 50 + 1;
    if (!smp_lock_acquire(&queue.lock, slot, start, budget)) { return timer_ticks() - start >= budget; }
    smp_lock_release(&queue.lock, slot);
    return false;
}

static bool queue_consume(struct smp_worker *w, uint64_t request, unsigned slot)
{
    uint64_t budget = timer_frequency() / 4 + 1;
    unsigned completed = 0;
    while (acquire(&w->request) == request) {
        if (!smp_lock_acquire(&queue.lock, slot, timer_ticks(), budget)) { return false; }
        unsigned job = queue.next;
        bool claimed = job < queue.total && acquire(&w->request) == request;
        if (claimed) {
            queue.next = job + 1;
            queue.owners[job] = (uint8_t)(slot + 1);
        }
        smp_lock_release(&queue.lock, slot);
        if (!claimed) { break; }
        queue.results[job] = checksum(request + job);
        publish(&w->queue_jobs, ++completed);
    }
    return true;
}

static void execute_queue(struct smp_worker *w, uint64_t request)
{
    unsigned slot = (unsigned)(w - smp_workers);
    w->result = queue.total ? queue_consume(w, request, slot) : lock_wait_test(slot);
    publish(&w->reply, request);
}

/* Never returns: it loads the kernel's PAC key for what it calls (task 564). */
#ifdef OUROS_BRANCH_PROTECTION
__attribute__((target("branch-protection=bti")))
#endif
_Noreturn CPU_LIFECYCLE_CODE void smp_worker_main(struct smp_worker *w, uint64_t entry_el)
{
    w->entry_el = entry_el;
    if (!mmu_enable_secondary()) { worker_poweroff(w, BAD_MMU); }
#ifdef OUROS_BRANCH_PROTECTION
    /* After the MMU is on, as on the boot CPU: a PAC depends on it. */
    uint64_t key[2];
    if (branch_protection_key(key, false)) { arch_pac_enable(key[0], key[1]); }
#endif
    publish(&w->phase, READY);
    unsigned slot = (unsigned)(w - smp_workers);
    cpu_idle_start(slot + 1);
    uint64_t seen = 0;
    for (;;) {
        lockup_progress();
        worker_watchdog(w);
        uint64_t request = acquire(&w->request);
        if (request == seen) {
            uint64_t flags = irq_save(), route = acquire(&w->irq_state);
            bool deep = target_mask(route) && !(flags & 0x80);
            if (deep) {
                __atomic_store_n(&sleeping_targets[slot], (unsigned)route, __ATOMIC_RELEASE);
                __asm__ volatile("dmb sy" ::: "memory");
            }
            if (acquire(&w->request) == seen) {
                /* The governor picks WFI or CPU_SUSPEND from recent idle
                 * lengths (task 584); WFE when no IRQ can wake this CPU. */
                enum idle_state state = deep ? cpu_idle_choose(slot + 1, 0) : IDLE_WFE;
                cpu_idle_enter(slot + 1, state);
                if (state == IDLE_SUSPEND && smp_idle_suspend()) {
                } else if (deep) {
                    __asm__ volatile("dsb sy; wfi" ::: "memory");
                } else {
                    __asm__ volatile("wfe" ::: "memory");
                }
                cpu_idle_leave(slot + 1);
            }
            if (deep) { __atomic_store_n(&sleeping_targets[slot], 0, __ATOMIC_RELEASE); }
            irq_restore(flags);
            continue;
        }
        seen = request;
        if (request == STOP_REQUEST) { worker_poweroff(w, STOPPING); }
        if (request == FAULT_REQUEST) {
            smp_test_break();
            publish(&w->phase, FAULT_PARKED);
        } else if (request == PARK_REQUEST) {
            publish(&w->phase, PARKED);
        } else if (request == RESUME_REQUEST) {
            publish(&w->phase, READY);
        } else if (request & CANCEL_BIT) {
            publish(&w->reply, request);
        } else if (request & ROUTE_BIT) {
            worker_irq_config(w, request & 1);
            publish(&w->reply, request);
        } else if (request & QUEUE_BIT) {
            execute_queue(w, request);
        } else if (request & MEMORY_BIT) {
            w->result = smp_memory_worker((unsigned)(w - smp_workers), w->rounds);
            publish(&w->reply, request);
        } else if (request & USER_BIT) {
            execute_user(w, request);
        } else if (request & HV_BIT) {
            execute_hv(w, request);
        } else {
            execute_checksum(w, request);
        }
    }
}

static void cpu_label(const struct smp_worker *w)
{
    console_write("Secondary CPU ");
    console_hex(w->affinity);
    console_write(" ");
}

static void firmware_status(int32_t status)
{
    if (status < 0) { console_write("-"); }
    console_u64(status < 0 ? (uint64_t)(-(int64_t)status) : (uint64_t)status);
}

static int32_t affinity_state(const struct smp_worker *w)
{ return psci_call(conduit, PSCI_AFFINITY_INFO, w->affinity); }

static CPU_LIFECYCLE_CODE bool discover(const void *dtb)
{
    if (conduit != PSCI_NONE) { return true; }
    struct arm_topology topology;
    enum psci_conduit method = psci_discover(dtb, 0x200000);
    if (method == PSCI_NONE || !arm_topology_read(dtb, 0x200000, &topology)) {
        console_write("Secondary CPU topology or PSCI unavailable.\n");
        return false;
    }
    uint64_t boot = arm_cpu_affinity();
    unsigned count = 0;
    for (unsigned i = 0; i < topology.count; ++i) {
        const struct arm_cpu *cpu = &topology.cpu[i];
        if (!cpu->enabled || !cpu->psci || cpu->affinity == boot) { continue; }
        if (count == SMP_WORKER_LIMIT) {
            console_write("Secondary CPU topology exceeds worker capacity.\n");
            return false;
        }
        smp_workers[count++].affinity = cpu->affinity;
    }
    if (!count) {
        console_write("No PSCI secondary CPUs in the device tree.\n");
        return false;
    }
    int32_t version = psci_call(method, PSCI_VERSION, 0);
    if (version < 2 || psci_call(method, PSCI_AFFINITY_INFO, boot) != PSCI_ON ||
        (version >= 0x10000 &&
         (psci_call(method, PSCI_FEATURES, PSCI_CPU_ON) < 0 || psci_call(method, PSCI_FEATURES, PSCI_CPU_OFF) < 0))) {
        console_write("Firmware refused secondary CPU lifecycle support.\n");
        return false;
    }
    worker_count = count;
    conduit = method;
#ifdef OUROS_IDLE_STATES
    /* PSCI 1.0 reports CPU_SUSPEND through PSCI_FEATURES; 0.2 always has it. */
    cpu_idle_set_suspend(version < 0x10000 || psci_call(method, PSCI_FEATURES, PSCI_CPU_SUSPEND) >= 0);
#endif
    return true;
}

static bool stack_intact(const struct smp_worker *w)
{ return *(const volatile uint64_t *)(uintptr_t)(w->stack_top - STACK_BYTES) == STACK_CANARY; }

static bool release_stack(struct smp_worker *w)
{
    bool intact = stack_intact(w);
    if (!smp_memory_reclaim((unsigned)(w - smp_workers))) {
        w->retained = true;
        cpu_label(w);
        console_write("page lease release unverified.\n");
        return false;
    }
    if (!stack_free(w->stack_top - STACK_BYTES)) {
        w->retained = true;
        cpu_label(w);
        console_write("stack release failed.\n");
        return false;
    }
    pages_magazine_drain((unsigned)(w - smp_workers), true);
    w->stack_top = 0;
    w->retained = false;
    if (w->route.saved) {
        cpu_label(w);
        console_write("SGI restore unverified at CPU_OFF.\n");
    }
    if (w->timer_route.saved) {
        cpu_label(w);
        console_write("Timer PPI restore unverified at CPU_OFF.\n");
    }
    w->route = (struct gic_sgi_route){0};
    w->timer_route = (struct gic_ppi_route){0};
    publish(&w->irq_state, 0);
    if (!intact) {
        cpu_label(w);
        console_write("stack canary changed.\n");
    }
    return intact;
}

static bool online(const struct smp_worker *w) { return w->stack_top && !w->retained && acquire(&w->phase) == READY; }

static unsigned online_mask(void)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (online(&smp_workers[i])) { mask |= 1u << i; }
    }
    return mask;
}

static bool parked(uint64_t phase) { return phase == PARKED || phase == FAULT_PARKED; }

struct smp_worker_counts smp_count_workers(void)
{
    struct smp_worker_counts counts = {0};
    for (unsigned i = 0; i < worker_count; ++i) {
        const struct smp_worker *worker = &smp_workers[i];
        if (!worker->stack_top) { continue; }
        switch (acquire(&worker->phase)) {
            case READY:
                if (worker->retained) {
                    ++counts.transitioning;
                } else {
                    ++counts.ready;
                }
                break;
            case PARKED: ++counts.parked; break;
            case FAULTED:
            case FAULT_PARKED:
            case BAD_MMU:
            case OFF_RETURNED: ++counts.faulted; break;
            default: ++counts.transitioning; break;
        }
    }
    return counts;
}

/* A CPU lifecycle transition takes microseconds on hardware. The budget only
 * decides when to declare it lost; one second was too short for a loaded
 * QEMU host (the flaky "transition unverified" and an SMP soak), so wait up
 * to TRANSITION_SECONDS (task 561). */
enum { TRANSITION_SECONDS = 5 };
static bool await_phase(const struct smp_worker *w, uint64_t phase, uint64_t next)
{
    uint64_t start = timer_ticks(), frequency = timer_frequency();
    uint64_t timeout = frequency * TRANSITION_SECONDS, interval = frequency / 100 + 1;
    uint64_t next_wake = interval, elapsed;
    do {
        uint64_t observed = acquire(&w->phase);
        if (observed == next) { return stack_intact(w); }
        if (observed != phase) { break; }
        elapsed = timer_ticks() - start;
        /* A parked worker may be entering WFE after its IRQ route was
         * removed. Re-signal the published request within the same budget. */
        if (phase != STARTING && elapsed >= next_wake && elapsed < timeout) {
            wake_workers();
            next_wake = elapsed + interval;
        }
        __asm__ volatile("yield");
    } while (elapsed < timeout);
    return false;
}

static bool transition(struct smp_worker *w, uint64_t request, uint64_t phase, uint64_t next)
{
    publish(&w->request, request);
    wake_workers();
    if (await_phase(w, phase, next)) { return true; }
    w->retained = true;
    cpu_label(w);
    console_write("transition unverified, stack retained. phase=");
    console_u64(acquire(&w->phase));
    console_write(" expected=");
    console_u64(next);
    console_write(stack_intact(w) ? " canary=ok\n" : " canary=bad\n");
    return false;
}

static bool resume_worker(struct smp_worker *w, bool report)
{
    uint64_t phase = acquire(&w->phase);
    if (!w->stack_top || w->retained || !parked(phase) || !stack_intact(w) || affinity_state(w) != PSCI_ON ||
        !transition(w, RESUME_REQUEST, phase, READY)) {
        return false;
    }
    ++w->resumes;
    if (report) {
        cpu_label(w);
        console_write("resumed at EL1.\n");
    }
    return true;
}

static bool start_worker(struct smp_worker *w)
{
    if (online(w)) { return true; }
    if (resume_worker(w, true)) { return true; }
    if (w->stack_top || affinity_state(w) != PSCI_OFF) {
        cpu_label(w);
        console_write("startup unavailable. See smpinfo.\n");
        return false;
    }
#ifdef OUROS_PI5
    /* Some Pi firmware leaves a core pending on CPU_ON after CPU_OFF. */
    if (acquire(&w->phase) >= STOPPING) {
        cpu_label(w);
        console_write("reboot required after CPU_OFF.\n");
        return false;
    }
#endif
    uint64_t page;
    if (!stack_alloc(&page)) {
        console_write("No page for secondary CPU stack.\n");
        return false;
    }
    if (!mmu_dma_buffer(page, STACK_BYTES)) {
        (void)stack_free(page);
        console_write("Secondary CPU stack requires writable Normal-NC RAM.\n");
        return false;
    }
    *(volatile uint64_t *)(uintptr_t)page = STACK_CANARY;
    w->entry_el = w->esr = w->pc = w->job_ticks = 0;
    w->off_status = 0;
    publish(&w->phase, STARTING);
    publish(&w->reply, 0);
    publish(&w->request, 0);
    publish(&w->ipi_request, 0);
    publish(&w->ipi_reply, 0);
    publish(&w->stack_top, page + STACK_BYTES);
    __asm__ volatile("dsb sy" ::: "memory");
    int32_t status = psci_call_args(conduit, PSCI_CPU_ON, w->affinity, (uintptr_t)smp_secondary_entry, (uintptr_t)w);
    if (status) {
        cpu_label(w);
        console_write("PSCI CPU_ON returned ");
        firmware_status(status);
        console_write(".\n");
        if (affinity_state(w) == PSCI_OFF) {
            (void)release_stack(w);
        } else {
            w->retained = true;
        }
        return false;
    }
    if (await_phase(w, STARTING, READY)) {
        ++w->launches;
        cpu_label(w);
        console_write("online at EL1, entered EL");
        console_u64(w->entry_el);
        console_write(".\n");
        return true;
    }
    w->retained = true;
    publish(&w->request, STOP_REQUEST);
    wake_workers();
    cpu_label(w);
    console_write("startup unverified, stack retained.\n");
    return false;
}

static CPU_LIFECYCLE_CODE bool reap_offline(struct smp_worker *w)
{
    /* As await_phase: CPU_OFF is quick on hardware, slow on a loaded host. */
    uint64_t start = timer_ticks(), hz = timer_frequency() * 5;
    uint64_t next_poll = 0;
    do {
        uint64_t phase = acquire(&w->phase);
        if (phase == OFF_RETURNED) { break; }
        uint64_t elapsed = timer_ticks() - start;
        if (phase >= STOPPING && elapsed >= next_poll) {
            if (affinity_state(w) == PSCI_OFF) { return release_stack(w); }
            next_poll = elapsed + hz / 1000 + 1;
        }
        __asm__ volatile("yield");
    } while (timer_ticks() - start < hz);
    w->retained = true;
    cpu_label(w);
    console_write("shutdown unverified, stack retained.\n");
    return false;
}

static bool release_ipi(void)
{
    if (!mmu_smp_release() || !irq_release_sgi()) { return false; }
    ipi_controller = NULL;
    ipi_blocked = false;
    return true;
}

bool smp_shutdown(void)
{
    if (!irq_release_worker_serial((1u << SMP_WORKER_LIMIT) - 1)) { return false; }
    bool active = false, clean = true, retained = false;
    for (unsigned i = 0; i < worker_count; ++i) {
        struct smp_worker *w = &smp_workers[i];
        if (w->stack_top) {
            publish(&w->request, STOP_REQUEST);
            active = true;
        }
    }
    batch_mask = 0;
    batch_queue = false;
    if (active) { wake_workers(); }
    for (unsigned i = 0; i < worker_count; ++i) {
        struct smp_worker *w = &smp_workers[i];
        if (w->stack_top && !reap_offline(w)) {
            clean = false;
            retained |= w->stack_top != 0;
        }
    }
    if (retained) { return false; }
    pages_magazine_drain(SMP_LOCK_BOOT, false);
    queue.lock = (struct smp_lock){0};
    queue_unverified = false;
    return release_ipi() && clean;
}

static unsigned park_workers(unsigned mask, bool report)
{
    if (!irq_release_worker_serial(mask)) {
        console_write("CPU park refused: UART IRQ route still owned.\n");
        return 0;
    }
    unsigned count = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        if (!w->stack_top || w->retained) { continue; }
        uint64_t phase = acquire(&w->phase);
        if (parked(phase) || (phase == READY && transition(w, PARK_REQUEST, READY, PARKED))) {
            pages_magazine_drain(i, false);
            ++count;
        }
    }
    if (report) {
        console_write("Secondary CPUs parked=");
        console_u64(count);
        console_write("\n");
    }
    return count;
}

unsigned smp_park_io_worker(unsigned mask, unsigned sequence)
{
    unsigned count = 0, slots[SMP_WORKER_LIMIT];
    for (unsigned i = 0; i < worker_count; ++i) {
        if ((mask & (1u << i)) && online(&smp_workers[i])) { slots[count++] = i; }
    }
    if (!count) { return SMP_WORKER_LIMIT; }
    unsigned slot = slots[sequence % count];
    return park_workers(1u << slot, false) == 1 ? slot : SMP_WORKER_LIMIT;
}

bool smp_resume_io_worker(unsigned slot) { return slot < worker_count && resume_worker(&smp_workers[slot], false); }

static void information(void)
{
    for (unsigned i = 0; i < worker_count; ++i) {
        const struct smp_worker *w = &smp_workers[i];
        uint64_t phase = acquire(&w->phase);
        const char *state = !w->stack_top ? "off"
            : w->retained                 ? "retained"
            : phase == READY              ? "online"
            : phase == PARKED             ? "parked"
            : phase == FAULT_PARKED       ? "fault-parked"
                                          : "transition";
        int32_t psci = affinity_state(w);
        cpu_label(w);
        console_write("state=");
        console_write(state);
        console_write(" launches=");
        console_u64(w->launches);
        console_write(" jobs=");
        console_u64(w->verified);
        if (w->stack_top) {
            console_write(" stack=");
            console_hex(w->stack_top - STACK_BYTES);
        }
        console_write(" resumes=");
        console_u64(w->resumes);
        console_write(" psci=");
        console_write(
            psci == PSCI_ON            ? "on"
                : psci == PSCI_OFF     ? "off"
                : psci == PSCI_PENDING ? "pending"
                                       : "unavailable");
        uint64_t irq = acquire(&w->irq_state);
        if (ipi_controller || acquire(&w->ipi_count)) {
            console_write(" sgi=");
            console_write(
                target_mask(irq)                ? "ready"
                    : !irq                      ? "off"
                    : irq == IRQ_RESTORE_FAILED ? "restore-failed"
                    : irq == IRQ_SETUP_FAILED   ? "unavailable"
                                                : "irq-failed");
            if (target_mask(irq)) {
                console_write(" gic_target=");
                console_hex(irq);
            }
            console_write(" ipis=");
            console_u64(acquire(&w->ipi_count));
            console_write(" tlb=");
            console_u64(acquire(&w->tlb_count));
            console_write(" iar=");
            console_hex(acquire(&w->ipi_token));
        }
        if (phase != STARTING && phase != READY) {
            if (phase == BAD_MMU) { console_write(" MMU setup failed"); }
            if (phase == OFF_RETURNED) {
                console_write(" CPU_OFF status=");
                firmware_status(w->off_status);
            }
            if ((phase == FAULT_PARKED || phase == FAULTED || phase == OFF_RETURNED) && w->esr) {
                console_write(" ESR=");
                console_hex(w->esr);
                console_write(" PC=");
                console_hex(w->pc);
            }
        }
        console_write("\n");
    }
    if (batch_mask) {
        unsigned ready = 0, count = 0, completed = 0;
        uint64_t request = sequence | (batch_queue ? QUEUE_BIT : 0);
        for (unsigned i = 0; i < worker_count; ++i) {
            if (!(batch_mask & (1u << i))) { continue; }
            ++count;
            ready += acquire(&smp_workers[i].reply) == request;
            if (batch_queue) { completed += (unsigned)acquire(&smp_workers[i].queue_jobs); }
        }
        if (batch_queue) {
            console_write("Secondary queue jobs=");
            console_u64(queue.total);
            console_write(" completed=");
            console_u64(completed);
        } else {
            console_write("Secondary batch=");
            console_u64(sequence);
        }
        console_write(" replies=");
        console_u64(ready);
        console_write("/");
        console_u64(count);
        console_write("\n");
    }
    if (queue_unverified) { console_write("Secondary queue requires smpstop before reuse.\n"); }
}

static unsigned resident_mask(void)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (smp_workers[i].stack_top) { mask |= 1u << i; }
    }
    return mask;
}

static bool wait_value(const uint64_t *field, uint64_t value, uint64_t start, uint64_t timeout, bool wake_route)
{
    uint64_t interval = timer_frequency() / 100 + 1, next_wake = interval, elapsed;
    do {
        if (acquire(field) == value) { return true; }
        elapsed = timer_ticks() - start;
        if (wake_route && elapsed >= next_wake && elapsed < timeout) {
            /* A just-restarted CPU may still be entering its unrouted WFE
             * loop. Re-signal the same mailbox request. The worker's seen
             * sequence makes applying the route an at-most-once operation. */
            wake_workers();
            next_wake = elapsed + interval;
        }
        __asm__ volatile("yield");
    } while (elapsed < timeout);
    return false;
}

static bool route_workers(unsigned mask, bool enable)
{
    if (!mask) { return true; }
    if (sequence == MAX_SEQUENCE) { return false; }
    uint64_t request = ROUTE_BIT | (++sequence << 1) | enable;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        if (enable && target_mask(acquire(&w->irq_state))) {
            mask &= ~(1u << i);
            continue;
        }
        publish(&w->request, request);
    }
    wake_workers();
    /* A route change takes microseconds, but a loaded host can stall a
     * worker's virtual CPU for over a second (the weekly 8-CPU soak): wait
     * as long as for a lifecycle transition (task 561). */
    uint64_t start = timer_ticks(), hz = timer_frequency() * TRANSITION_SECONDS;
    bool clean = true;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        bool replied = wait_value(&w->reply, request, start, hz, true);
        if (!replied || !stack_intact(w) ||
            (enable ? !target_mask(acquire(&w->irq_state)) : acquire(&w->irq_state) != 0)) {
            cpu_label(w);
            console_write(
                replied ? "SGI setup or restore unverified: route state "
                        : "SGI setup or restore unverified: no reply ");
            console_u64(acquire(&w->irq_state));
            console_write(".\n");
            clean = false;
        } else if (!enable) {
            /* With IRQs masked and pending state cleared, retire any old request. */
            publish(&w->ipi_request, acquire(&w->ipi_reply));
        }
    }
    return clean;
}

static uint8_t ipi_targets(unsigned mask)
{
    uint8_t targets = ipi_source;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        const struct smp_worker *w = &smp_workers[i];
        uint64_t irq = acquire(&w->irq_state);
        if (w->retained || !target_mask(irq) || (targets & irq)) { return 0; }
        targets |= (uint8_t)irq;
    }
    return targets & ~ipi_source;
}

static void irq_mode(bool enable)
{
    unsigned mask = resident_mask();
    if (!enable) {
        bool clean =
            irq_release_worker_serial(mask) && (!ipi_controller || (route_workers(mask, false) && release_ipi()));
        if (!clean) { ipi_blocked = true; }
        console_write(clean ? "Secondary SGI routes released.\n" : "Secondary SGI cleanup unverified.\n");
        return;
    }
    if (!mask) {
        console_write("Start secondary CPUs with smpstart.\n");
        return;
    }
    if (ipi_blocked) {
        console_write("Release the old routes with smpirq off.\n");
        return;
    }
    if (!ipi_controller) {
        ipi_controller = irq_claim_sgi();
        if (!ipi_controller) {
            console_write("Secondary SGI unavailable. Check irqinit and resinfo.\n");
            return;
        }
        ipi_source = gic_sgi_target(ipi_controller);
    }
    if (!ipi_source || !route_workers(mask, true) || !ipi_targets(mask)) {
        ipi_blocked = !(route_workers(mask, false) && release_ipi());
        console_write("Secondary SGI setup refused. Workers use event wakeups.\n");
        return;
    }
    console_write("Secondary SGI routes ready.\n");
}

/* A reusable stop leaves cores resident in EL1. Terminal system shutdown
 * still uses PSCI and verifies that stacks can be released. */
static bool stop_resident_workers(void)
{
    if (batch_mask || user_pending || hv_pending) { return false; }
    unsigned mask = resident_mask();
    unsigned residents = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        if (smp_workers[i].retained || acquire(&worker_spis[i].intid)) { return false; }
        ++residents;
    }
    if (park_workers(mask, true) != residents) { return false; }
    if (ipi_controller && (!route_workers(mask, false) || !release_ipi())) { return false; }
    if (mask) {
        for (unsigned i = 0; i < worker_count; ++i) {
            if ((mask & (1u << i)) && !smp_memory_reclaim(i)) { return false; }
        }
        pages_magazine_drain(SMP_LOCK_BOOT, false);
    }
    queue.lock = (struct smp_lock){0};
    queue_unverified = false;
    return true;
}

static bool ipi_exchange(unsigned mask, unsigned op, unsigned *replies)
{
    *replies = 0;
    uint8_t targets = ipi_targets(mask);
    if (ipi_blocked || !targets) { return false; }
    uint64_t request = (++ipi_sequence << IPI_SHIFT) | op;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (mask & (1u << i)) { publish(&smp_workers[i].ipi_request, request); }
    }
    bool verified = ipi_operation(op);
    *replies = verified && op != IPI_PING;
    bool complete = gic_sgi_send(ipi_controller, targets);
    uint64_t start = timer_ticks(), hz = timer_frequency();
    for (unsigned i = 0; complete && i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        if (!wait_value(&w->ipi_reply, request, start, hz, false)) {
            complete = false;
        } else if (acquire(&w->ipi_verified)) {
            ++*replies;
        } else {
            verified = false;
        }
    }
    ipi_blocked = !complete;
    return complete && verified;
}
bool smp_spi_bind(unsigned worker, unsigned intid, bool recurring, bool (*ack)(void *), void *context)
{
    unsigned replies;
    if (worker >= worker_count || intid < 32 || intid >= 1020 || !ack || batch_mask || user_pending ||
        !online(&smp_workers[worker]) || acquire(&worker_spis[worker].intid) ||
        !ipi_exchange(1u << worker, IPI_PING, &replies) || replies != 1) {
        return false;
    }
    struct worker_spi *spi = &worker_spis[worker];
    spi->ack = ack;
    spi->context = context;
    spi->recurring = recurring;
    publish(&spi->errors, 0);
    publish(&spi->received, 0);
    publish(&spi->intid, intid);
    spi_next_worker = (worker + 1) % SMP_WORKER_LIMIT;
    return true;
}
struct smp_spi_result smp_spi_read(unsigned worker)
{
    const struct worker_spi *spi = &worker_spis[worker];
    uint64_t received = acquire(&spi->received);
    return (struct smp_spi_result){received, acquire(&spi->errors)};
}
bool smp_spi_unbind(unsigned worker)
{
    unsigned replies;
    if (worker >= worker_count || !acquire(&worker_spis[worker].intid) ||
        !ipi_exchange(1u << worker, IPI_PING, &replies) || replies != 1) {
        return false;
    }
    publish(&worker_spis[worker].intid, 0);
    return true;
}

static unsigned available_routed_workers(bool require_el2, unsigned *routed)
{
    *routed = 0;
    if (batch_mask || user_pending || hv_pending || ipi_blocked || !ipi_controller) { return 0; }
    unsigned mask = online_mask(), usable = 0, count = 0, replies;
    for (unsigned i = 0; i < worker_count; ++i) {
        struct smp_worker *w = &smp_workers[i];
        if ((mask & (1u << i)) && target_mask(acquire(&w->irq_state)) && stack_intact(w) &&
            (!require_el2 || acquire(&w->entry_el) == 2)) {
            usable |= 1u << i;
            ++count;
        }
    }
    if (!count || !ipi_exchange(usable, IPI_PING, &replies) || replies != count) { return 0; }
    *routed = usable;
    return count;
}

unsigned smp_user_workers(unsigned *routed) { return available_routed_workers(false, routed); }

unsigned smp_hv_workers(unsigned *routed) { return available_routed_workers(true, routed); }

/* Called either by the boot CPU's lower-EL IRQ or its quiescence loop. */
void smp_user_kick(void)
{
    uint64_t now = timer_ticks();
    uint8_t targets = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(user_pending & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        if (acquire(&w->reply) == user_request) { continue; }
        const struct smp_user_slice *s = user_jobs[i].slice;
        uint64_t begin = acquire(&s->begin);
        uint64_t grace = !s->budgeted && acquire(&w->timer_local) ? user_timer_grace : 0;
        bool cancelling = acquire(&user_jobs[i].cancel) == user_request;
        bool cut = user_cut && begin && (int64_t)(now - user_cut) >= 0;
        if (!cancelling && !cut && (!begin || (int64_t)(now - smp_slice_deadline(s, begin)) < (int64_t)grace)) {
            continue;
        }
        if (acquire(&user_jobs[i].interrupt) != user_request || (int64_t)(now - user_retry) >= 0) {
            publish(&user_jobs[i].interrupt, user_request);
            targets |= (uint8_t)acquire(&w->irq_state);
        }
    }
    if (targets && ipi_controller) {
        (void)gic_sgi_send(ipi_controller, targets);
        user_retry = now + timer_frequency() / 500 + 1;
    }
}

void smp_user_round(
    struct smp_user_slice *slices, unsigned worker_mask, uint64_t kernel_root, const struct smp_user_slice *boot_slice,
    void (*run_boot)(void *), void *context)
{
    unsigned index = 0, pending = 0;
    uint64_t request = USER_BIT | (++user_sequence & (HV_BIT - 1));
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(worker_mask & (1u << i))) { continue; }
        user_jobs[i].slice = &slices[index++];
        user_jobs[i].kernel_root = kernel_root;
        publish(&user_jobs[i].interrupt, 0);
        publish(&user_jobs[i].cancel, 0);
        pending |= 1u << i;
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if (pending & (1u << i)) { publish(&smp_workers[i].request, request); }
    }
    uint64_t start = timer_ticks(), hz = timer_frequency();
    lockup_progress();
    bool soft_scope = lockup_soft_scope(true);
    user_timer_grace = hz / 50 + 1;
    user_cut = 0;
    user_request = request;
    user_pending = pending;
    user_retry = start;
    wake_workers();
    if (run_boot) {
        user_storage_round = boot_slice == NULL && pending;
        run_boot(context);
        user_storage_round = false;
        /* The boot lane's own task handed a call to the broker. */
        if (pending && boot_slice && ended_early(boot_slice)) { smp_user_cut(timer_ticks() + hz / SMP_CUT_DIVISOR); }
    }
    bool wait_for_worker = !run_boot && pending && !(pending & (pending - 1)) && slices[0].tickless;
    if (wait_for_worker) {
        uint64_t irq = irq_save();
        user_tickless_wait = true;
        const struct smp_worker *worker = &smp_workers[__builtin_ctz(pending)];
        irq_process_tickless(start + (acquire(&worker->timer_local) ? hz : hz / 2));
        irq_restore(irq);
    }
    bool cancelling = false;
    while (pending) {
        smp_user_kick();
        for (unsigned i = 0; i < worker_count; ++i) {
            if (!(pending & (1u << i))) { continue; }
            struct smp_worker *w = &smp_workers[i];
            struct smp_user_slice *s = user_jobs[i].slice;
            if (acquire(&w->reply) == request) {
                if (!stack_intact(w)) { s->irq_ok = false; }
                if (pending & ~(1u << i) && acquire(&user_jobs[i].interrupt) != request && ended_early(s)) {
                    smp_user_cut(timer_ticks() + hz / SMP_CUT_DIVISOR);
                }
                user_jobs[i].slice = NULL;
                pending &= ~(1u << i);
                continue;
            }
        }
        user_pending = pending;
        if (pending && timer_ticks() - start >= hz) {
            if (cancelling) {
                /* Workers still own frame pointers and may still execute on
                 * the app mappings. Never unwind the caller in this state. */
                console_write("FATAL: secondary EL0 cancellation unacknowledged. App mappings retained. Reboot.\n");
                cpu_halt();
            }
            for (unsigned i = 0; i < worker_count; ++i) {
                if (pending & (1u << i)) { publish(&user_jobs[i].cancel, request); }
            }
            wake_workers();
            cancelling = true;
            start = timer_ticks();
        }
        if (pending) {
            if (wait_for_worker) {
                __asm__ volatile("wfe" ::: "memory");
            } else {
                __asm__ volatile("yield");
            }
        }
    }
    if (wait_for_worker) {
        uint64_t irq = irq_save();
        user_tickless_wait = false;
        irq_process_deadline(0);
        irq_restore(irq);
    }
    (void)lockup_soft_scope(soft_scope);
}

void smp_hv_kick(unsigned worker_mask)
{
    unsigned active = worker_mask & __atomic_load_n(&hv_pending, __ATOMIC_ACQUIRE);
    if (!ipi_controller || !active) { return; }
    uint8_t targets = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(active & (1u << i))) { continue; }
        const struct smp_worker *w = &smp_workers[i];
        uint64_t irq = acquire(&w->irq_state);
        if (target_mask(irq)) { targets |= (uint8_t)irq; }
    }
    if (targets) { (void)gic_sgi_send(ipi_controller, targets); }
}

void smp_hv_round(
    const smp_hv_fn *lanes, void *const *contexts, unsigned worker_mask, void (*run_boot)(void *), void *boot_context)
{
    unsigned index = 0, pending = 0;
    uint64_t request = HV_BIT | (++hv_sequence & (HV_BIT - 1));
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(worker_mask & (1u << i))) { continue; }
        hv_jobs[i].fn = lanes[index];
        hv_jobs[i].context = contexts[index];
        ++index;
        pending |= 1u << i;
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if (pending & (1u << i)) { publish(&smp_workers[i].request, request); }
    }
    uint64_t start = timer_ticks(), hz = timer_frequency();
    lockup_progress();
    __atomic_store_n(&hv_pending, pending, __ATOMIC_RELEASE);
    wake_workers();
    if (run_boot) { run_boot(boot_context); }
    while (pending) {
        for (unsigned i = 0; i < worker_count; ++i) {
            if (!(pending & (1u << i))) { continue; }
            struct smp_worker *w = &smp_workers[i];
            if (acquire(&w->reply) == request) {
                hv_jobs[i].fn = NULL;
                hv_jobs[i].context = NULL;
                pending &= ~(1u << i);
            }
        }
        __atomic_store_n(&hv_pending, pending, __ATOMIC_RELEASE);
        if (pending && timer_ticks() - start >= hz) {
            console_write("FATAL: secondary EL2 quiescence unverified. Reboot.\n");
            cpu_halt();
        }
        __asm__ volatile("yield");
    }
}

static uint64_t io_batches[SMP_IO_KINDS][SMP_WORKER_LIMIT], io_batch_peak;
static uint64_t io_fallback[SMP_IO_KINDS];
static unsigned io_next[SMP_IO_KINDS];

struct io_job {
    smp_hv_fn complete;
    void *context;
    unsigned expected, calls;
    bool executed;
};

static void finish_io(unsigned cpu, void *context)
{
    struct io_job *job = context;
    if (job->calls++ || cpu != job->expected) { return; }
    job->executed = true;
    job->complete(cpu, job->context);
}

bool smp_io_complete_routed(enum smp_io_kind kind, smp_hv_fn complete, void *context, unsigned *routed)
{
    unsigned mask;
    if (routed) { *routed = 0; }
    if ((unsigned)kind >= SMP_IO_KINDS || !complete || smp_current_worker()) { return false; }
    if (kind == SMP_IO_BLOCK && user_storage_round) {
        /* Leave worker EL0 slices alone during the boot-lane write. The
         * caller validates this completion on the boot CPU. */
        ++storage_round_completions;
        return false;
    }
    if (!smp_user_workers(&mask)) {
        ++io_fallback[kind];
        return false;
    }
    unsigned slot = io_next[kind];
    while (!(mask & (1u << slot))) { slot = (slot + 1) % SMP_WORKER_LIMIT; }
    io_next[kind] = (slot + 1) % SMP_WORKER_LIMIT;
    uint64_t begin = timer_ticks();
    struct io_job job = {.complete = complete, .context = context, .expected = slot};
    smp_hv_fn callback = finish_io;
    void *argument = &job;
    smp_hv_round(&callback, &argument, 1u << slot, NULL, NULL);
    if (job.calls != 1 || !job.executed) {
        console_write("FATAL: invalid VirtIO completion ownership. Reboot.\n");
        cpu_halt();
    }
    uint64_t elapsed = timer_ticks() - begin;
    if (elapsed > io_batch_peak) { io_batch_peak = elapsed; }
    ++io_batches[kind][slot];
    /* Valid for related jobs during this same quiescent I/O pass. */
    if (routed) { *routed = mask; }
    return true;
}

static void io_completion_info(void)
{
    static const char *const names[] = {"block", "network"};
    for (unsigned kind = 0; kind < SMP_IO_KINDS; ++kind) {
        console_write("VirtIO worker batches ");
        console_write(names[kind]);
        for (unsigned slot = 0; slot < SMP_WORKER_LIMIT; ++slot) {
            console_write(" cpu");
            console_u64(slot + 1);
            console_write("=");
            console_u64(io_batches[kind][slot]);
        }
        console_write(" boot=");
        console_u64(io_fallback[kind]);
        console_write("\n");
    }
    console_write("VirtIO block completions during storage rounds=");
    console_u64(storage_round_completions);
    console_write("\n");
    console_write("VirtIO worker peak ticks=");
    console_u64(io_batch_peak);
    console_write(" counter_hz=");
    console_u64(timer_frequency());
    console_write("\n");
}

static void test_mapping(unsigned mask)
{
    if (!mmu_smp_prepare()) {
        console_write("SMP map unavailable. Check MMU and free pages.\n");
        return;
    }
    static const enum mmu_smp_check checks[] = {MMU_SMP_FIRST, MMU_SMP_UNMAPPED, MMU_SMP_SECOND, MMU_SMP_UNMAPPED};
    enum { STAGES = sizeof(checks) / sizeof(checks[0]) };
    unsigned replies[STAGES + 1] = {0}, step = 0;
    uint64_t flags = irq_save();
    for (; step < STAGES; ++step) {
        enum mmu_smp_check check = checks[step];
        if (step) { mmu_smp_publish(check == MMU_SMP_SECOND); }
        if (!ipi_exchange(mask, IPI_MAP + check, &replies[step])) { break; }
    }
    bool restored = ipi_exchange(mask, IPI_MAP + MMU_SMP_RESTORE, &replies[STAGES]);
    bool local = mmu_smp_restore();
    bool released = restored && local && mmu_smp_release();
    irq_restore(flags);
    console_write("SMP map CPUs A/unmapped/B/revoked/restored=");
    for (unsigned i = 0; i <= STAGES; ++i) {
        console_u64(replies[i]);
        console_write(i == STAGES ? "\n" : "/");
    }
    if (!released) {
        ipi_blocked = true;
        console_write("FAIL: SMP map pages retained. Use smpirq off or smpstop.\n");
        return;
    }
    console_write(
        step == STAGES ? "PASS: SMP remap, EL1 read-only and EL0 denial, roots and pages restored.\n"
                       : "FAIL: SMP map observations differ. Roots and pages restored.\n");
}

bool smp_probe_ipi(void)
{
    unsigned mask = online_mask(), replies = 0;
    return ipi_controller && !ipi_blocked && mask && ipi_targets(mask) && ipi_sequence < (UINT64_MAX >> IPI_SHIFT) &&
        ipi_exchange(mask, IPI_PING, &replies) && replies;
}

static void ipi_test(unsigned mask, unsigned op)
{
    if (!ipi_controller || ipi_blocked) {
        console_write("Enable secondary SGIs with smpirq on.\n");
        return;
    }
    unsigned requests = op == IPI_MAP ? 5 : 1;
    if (!ipi_targets(mask) || ipi_sequence > (UINT64_MAX >> IPI_SHIFT) - requests) {
        console_write("Selected secondaries require verified SGI routes.\n");
        return;
    }
    if (op == IPI_MAP) {
        test_mapping(mask);
        return;
    }
    unsigned replies;
    if (!ipi_exchange(mask, op, &replies)) {
        console_write("FAIL: secondary SGI acknowledgement missing. Use smpirq off.\n");
        return;
    }
    console_write(op == IPI_TLB ? "PASS: SMP TLB invalidations=" : "PASS: SMP IPI replies=");
    console_u64(replies);
    console_write("\n");
}

static bool submit_batch(unsigned rounds, bool shared)
{
    if (sequence == MAX_SEQUENCE) {
        console_write("Secondary CPU sequence exhausted.\n");
        return false;
    }
    if (shared && (queue_unverified || !smp_lock_idle(&queue.lock))) {
        console_write("Secondary queue requires smpstop before reuse.\n");
        return false;
    }
    unsigned mask = online_mask();
    if (!mask) {
        console_write("Start secondary CPUs with smpstart.\n");
        return false;
    }
    if (shared) {
        queue.total = rounds;
        queue.next = 0;
        for (unsigned i = 0; i < rounds; ++i) {
            queue.owners[i] = 0;
            queue.results[i] = 0;
        }
        if (!rounds && !smp_lock_acquire(&queue.lock, SMP_LOCK_BOOT, timer_ticks(), timer_frequency())) {
            console_write("Secondary queue lock unavailable.\n");
            return false;
        }
    }
    uint64_t request = ++sequence | (shared ? QUEUE_BIT : 0);
    batch_mask = mask;
    batch_queue = shared;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        if (shared) {
            publish(&w->queue_jobs, 0);
        } else {
            w->seed = (request << 16) ^ w->affinity ^ STACK_CANARY;
            w->rounds = rounds;
        }
        publish(&w->request, request);
    }
    wake_workers();
    return true;
}

static void memory_info(void)
{
    for (unsigned i = 0; i < worker_count; ++i) {
        cpu_label(&smp_workers[i]);
        smp_memory_print(i);
    }
}

static bool test_primary_pmm(void)
{
    uint64_t flags = irq_save(), page;
    irq_restore(flags);
    if (!page_alloc(&page)) { return false; }
    struct page_stats snapshot = pages_stats();
    bool freed = page_free(page);
    uint64_t restored = irq_save();
    irq_restore(flags);
    return freed && snapshot.ready && snapshot.allocated_pages &&
        snapshot.free_pages + snapshot.allocated_pages == snapshot.managed_pages && !((restored ^ flags) & 0x80);
}

static void test_memory(unsigned rounds)
{
    unsigned mask = online_mask();
    if (!mask) {
        console_write("Start secondary CPUs with smpstart.\n");
        return;
    }
    if (sequence == MAX_SEQUENCE || ipi_blocked || !mmu_dma_compatible() || !smp_memory_begin(mask)) {
        console_write("SMP memory test unavailable. Check smpinfo and smpmeminfo.\n");
        return;
    }
    struct page_stats before = pages_stats();
    struct heap_stats heap_before = heap_get_stats();
    uint64_t request = ++sequence | MEMORY_BIT;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        w->rounds = rounds;
        publish(&w->request, request);
    }
    wake_workers();

    unsigned pending = mask, acknowledged = 0, verified = 0, primary_cycles = 0;
    bool primary_ok = true;
    uint64_t start = timer_ticks(), budget = timer_frequency() * 5;
    while (pending && timer_ticks() - start < budget) {
        if (primary_ok && primary_cycles < rounds) {
            primary_ok = test_primary_pmm() && smp_heap_cycle(primary_cycles + 197);
            if (primary_ok) {
                ++primary_cycles;
            } else {
                smp_memory_abort();
            }
        }
        smp_memory_service();
        for (unsigned i = 0; i < worker_count; ++i) {
            unsigned bit = 1u << i;
            if (!(pending & bit)) { continue; }
            struct smp_worker *w = &smp_workers[i];
            if (acquire(&w->reply) != request && acquire(&w->phase) == READY) { continue; }
            pending &= ~bit;
            if (acquire(&w->reply) == request && stack_intact(w)) {
                acknowledged |= bit;
                if (w->result == 1) {
                    ++verified;
                    continue;
                }
            }
            smp_memory_abort();
        }
        __asm__ volatile("yield");
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if ((mask & ~acknowledged) & (1u << i)) {
            smp_workers[i].retained = true;
            cpu_label(&smp_workers[i]);
            console_write("memory work unverified. Use smpstop.\n");
        }
    }
    bool clean = smp_memory_finish(acknowledged);
    struct page_stats after = pages_stats();
    unsigned count = 0;
    for (unsigned i = 0; i < worker_count; ++i) { count += !!(mask & (1u << i)); }
    struct heap_stats heap_after = heap_get_stats();
    uint64_t heap_cycles = (uint64_t)(count + 1) * rounds;
    bool heap_good = heap_check() && heap_after.pages == heap_before.pages &&
        heap_after.objects == heap_before.objects &&
        heap_after.allocations - heap_before.allocations == 2 * heap_cycles &&
        heap_after.frees - heap_before.frees == 2 * heap_cycles;
    bool pass = verified == count && primary_ok && primary_cycles == rounds && clean &&
        before.free_pages == after.free_pages && before.allocated_pages == after.allocated_pages && heap_good;
    console_write("SMP PMM direct: primary allocation cycles=");
    console_u64(primary_cycles);
    console_write("\n");
    console_write(pass ? "PASS: SMP memory workers=" : "FAIL: SMP memory workers verified=");
    console_u64(verified);
    console_write(" rounds=");
    console_u64(rounds);
    console_write("\n");
    if (pass) {
        console_write("PASS: SMP heap allocation, growth and release cycles=");
        console_u64(heap_cycles);
        console_write("\n");
    }
    memory_info();
}

static bool await_reply(struct smp_worker *w, uint64_t request, uint64_t start, uint64_t hz)
{
    do {
        if (acquire(&w->reply) == request) { return stack_intact(w); }
        if (acquire(&w->phase) != READY) { break; }
        __asm__ volatile("yield");
    } while (timer_ticks() - start < hz);
    return false;
}

static bool verify_queue(unsigned mask, uint64_t request)
{
    if (queue.next != queue.total) { return false; }
    unsigned jobs[SMP_WORKER_LIMIT] = {0};
    for (unsigned i = 0; i < queue.total; ++i) {
        unsigned slot = (unsigned)queue.owners[i] - 1;
        if (slot >= worker_count || !(mask & (1u << slot)) || queue.results[i] != checksum(request + i)) {
            return false;
        }
        ++jobs[slot];
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if ((mask & (1u << i)) && jobs[i] != acquire(&smp_workers[i].queue_jobs)) { return false; }
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(mask & (1u << i))) { continue; }
        struct smp_worker *w = &smp_workers[i];
        w->verified += jobs[i];
        cpu_label(w);
        console_write("queue_jobs=");
        console_u64(jobs[i]);
        console_write("\n");
    }
    return true;
}

static void collect_queue(unsigned mask, uint64_t request, unsigned workers, bool cancel, bool pass)
{
    bool lock_test = !queue.total;
    if (lock_test) { smp_lock_release(&queue.lock, SMP_LOCK_BOOT); }
    if (!smp_lock_idle(&queue.lock)) { queue_unverified = true; }
    pass = pass && !queue_unverified;
    if (lock_test) {
        bool acquired = pass && smp_lock_acquire(&queue.lock, SMP_LOCK_BOOT, timer_ticks(), timer_frequency());
        if (acquired) { smp_lock_release(&queue.lock, SMP_LOCK_BOOT); }
        console_write(
            acquired ? "PASS: SMP lock timed out and was reacquired. Worker timeouts="
                     : "FAIL: SMP lock timeout or reuse. Verified worker timeouts=");
        console_u64(workers);
        console_write("\n");
    } else if (cancel) {
        console_write(pass ? "Secondary queue cancelled.\n" : "FAIL: secondary queue cancellation.\n");
    } else if (pass && verify_queue(mask, request)) {
        console_write("PASS: SMP queue verified jobs=");
        console_u64(queue.total);
        console_write(" workers=");
        console_u64(workers);
        console_write("\n");
    } else {
        console_write("FAIL: SMP queue results or cleanup differ.\n");
    }
}

static void collect_batch(bool cancel)
{
    if (!batch_mask) {
        console_write("No secondary batch.\n");
        return;
    }
    uint64_t request = sequence | (batch_queue ? QUEUE_BIT : 0);
    if (cancel) {
        /* A unique acknowledgement prevents an earlier cancel satisfying this one. */
        request |= CANCEL_BIT;
        for (unsigned i = 0; i < worker_count; ++i) {
            if (batch_mask & (1u << i)) { publish(&smp_workers[i].request, request); }
        }
        wake_workers();
    }
    uint64_t start = timer_ticks(), hz = timer_frequency();
    unsigned count = 0, verified = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        if (!(batch_mask & (1u << i))) { continue; }
        ++count;
        struct smp_worker *w = &smp_workers[i];
        bool acknowledged = await_reply(w, request, start, hz);
        bool good = acknowledged;
        if (good && !cancel) {
            if (batch_queue) {
                good = w->result == 1;
            } else {
                uint64_t expected = w->seed;
                for (unsigned round = 0; round < w->rounds; ++round) { expected = checksum(expected); }
                good = w->result == expected;
            }
        }
        if (!good) {
            cpu_label(w);
            console_write("work or stack verification failed.\n");
            if (!batch_queue || !acknowledged) { w->retained = true; }
            if (batch_queue && !acknowledged) { queue_unverified = true; }
            continue;
        }
        ++verified;
        if (cancel || batch_queue) { continue; }
        ++w->verified;
        cpu_label(w);
        console_write("job=");
        console_u64(request);
        console_write(" ticks=");
        console_u64(w->job_ticks);
        console_write("\n");
    }
    bool pass = verified == count;
    if (batch_queue) {
        collect_queue(batch_mask, request, verified, cancel, pass);
    } else if (cancel) {
        console_write(pass ? "Secondary batch cancelled.\n" : "FAIL: secondary batch cancellation.\n");
    } else {
        console_write(pass ? "PASS: secondary checksum jobs=" : "FAIL: secondary checksum jobs=");
        console_u64(count);
        console_write("\n");
    }
    batch_mask = 0;
    batch_queue = false;
}

static void test_fault(unsigned mask)
{
    if (!irq_release_worker_serial(mask)) {
        console_write("Secondary fault test refused: UART IRQ route still owned.\n");
        return;
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        struct smp_worker *w = &smp_workers[i];
        if (!(mask & (1u << i)) || !online(w)) { continue; }
        bool pass = transition(w, FAULT_REQUEST, READY, FAULT_PARKED) && w->esr == 0xf2000041ULL &&
            w->pc == (uintptr_t)smp_test_break;
        console_write(pass ? "PASS: secondary fault captured, worker parked.\n" : "FAIL: secondary fault recovery.\n");
        information();
        return;
    }
    console_write("Start secondary CPUs with smpstart.\n");
}

static unsigned select_workers(const char *arg)
{
    if (!*arg) { return (1u << worker_count) - 1; }
    if (arg[0] != '0' || (arg[1] != 'x' && arg[1] != 'X') || !arg[2]) { return 0; }
    uint64_t affinity = 0;
    for (arg += 2; *arg; ++arg) {
        unsigned digit = (unsigned)(*arg - '0');
        if (digit > 9) { digit = (unsigned)((*arg | 32) - 'a') + 10; }
        if (digit > 15 || (affinity >> 60)) { return 0; }
        affinity = (affinity << 4) | digit;
    }
    for (unsigned i = 0; i < worker_count; ++i) {
        if (smp_workers[i].affinity == affinity) { return 1u << i; }
    }
    return 0;
}
int smp_spi_select(const char *affinity, uint8_t *target)
{
    if (!affinity || !target || batch_mask || user_pending || ipi_blocked || !ipi_controller) { return -1; }
    if (affinity[0] == 'a' && affinity[1] == 'u' && affinity[2] == 't' && affinity[3] == 'o' && !affinity[4]) {
        for (unsigned offset = 0; offset < SMP_WORKER_LIMIT; ++offset) {
            unsigned worker = (spi_next_worker + offset) % SMP_WORKER_LIMIT;
            if (worker >= worker_count || !online(&smp_workers[worker]) || acquire(&worker_spis[worker].intid)) {
                continue;
            }
            uint8_t destination = ipi_targets(1u << worker);
            if (destination) {
                *target = destination;
                return (int)worker;
            }
        }
        return -1;
    }
    unsigned mask = *affinity ? select_workers(affinity) : 0;
    if (!mask || (mask & (mask - 1))) { return -1; }
    uint8_t destination = ipi_targets(mask);
    unsigned worker = (unsigned)__builtin_ctz(mask);
    if (!destination || !online(&smp_workers[worker])) { return -1; }
    *target = destination;
    return (int)worker;
}

static void timer_information(void)
{
    for (unsigned i = 0; i < worker_count; ++i) {
        const struct smp_worker *w = &smp_workers[i];
        cpu_label(w);
        console_write("timer=");
        console_write(acquire(&w->timer_local) ? "local" : target_mask(acquire(&w->irq_state)) ? "sgi" : "off");
        console_write(" arms=");
        console_u64(w->timer_arms);
        console_write(" expiries=");
        console_u64(w->timer_expiries);
        console_write(" cancels=");
        console_u64(w->timer_cancels);
        console_write(" watchdogs=");
        console_u64(w->timer_watchdogs);
        console_write("\n");
    }
}

/* CPU offline and online (task 545). Offline moves the CPU's UART route
 * home and powers it off with PSCI CPU_OFF (the worker closes its own SGI
 * and timer routes first); a CPU with
 * pending batch work or a bound peripheral IRQ is refused. */
static bool cpu_offline(unsigned slot)
{
    struct smp_worker *w = &smp_workers[slot];
    if (!w->stack_top) { return true; }
    if ((batch_mask & (1u << slot)) || user_pending || hv_pending || w->retained) {
        cpu_label(w);
        console_write("busy; offline refused.\n");
        return false;
    }
    if (acquire(&worker_spis[slot].intid)) {
        cpu_label(w);
        console_write("owns a peripheral IRQ route; close it before offline.\n");
        return false;
    }
    if (!irq_release_worker_serial(1u << slot)) {
        cpu_label(w);
        console_write("UART route did not move; offline refused.\n");
        return false;
    }
    /* Keep the SGI route until the worker stops: a worker in deep idle
     * wakes only by SGI, and it closes its own routes on the way to
     * CPU_OFF (worker_irq_off), as in smp_shutdown. */
    publish(&w->request, STOP_REQUEST);
    wake_workers();
    return reap_offline(w) && affinity_state(w) == PSCI_OFF;
}

static bool cpu_online(unsigned slot)
{
    struct smp_worker *w = &smp_workers[slot];
    if (!start_worker(w)) { return false; }
    return !ipi_controller || (route_workers(1u << slot, true) && ipi_targets(1u << slot));
}

bool smp_set_cpu_online(unsigned cpu, bool enable, bool *routed)
{
    *routed = false;
    if (!cpu || cpu > worker_count || !ipi_controller || ipi_blocked || batch_mask || user_pending || hv_pending) {
        return false;
    }
    unsigned slot = cpu - 1;
    struct smp_worker *w = &smp_workers[slot];
    bool changed = enable ? cpu_online(slot) : cpu_offline(slot);
    *routed = online(w) && !w->retained && target_mask(acquire(&w->irq_state));
    return changed && *routed == enable;
}

static unsigned cpu_cycles;

static void cpu_cycle(unsigned slot, unsigned count)
{
    uint64_t free_before = pages_stats().free_pages;
    unsigned offline = 0, online_count = 0, pings = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned others = online_mask() & ~(1u << slot), replies = 0;
        if (ipi_controller && !ipi_blocked && others && ipi_targets(others) &&
            ipi_exchange(others, IPI_PING, &replies)) {
            pings += replies;
        }
        if (!cpu_offline(slot)) { break; }
        ++offline;
        if (!cpu_online(slot)) { break; }
        ++online_count;
        ++cpu_cycles;
    }
    uint64_t free_after = pages_stats().free_pages;
    bool clean = offline == count && online_count == count && free_after == free_before;
    console_write(clean ? "PASS: CPU cycle " : "FAIL: CPU cycle ");
    cpu_label(&smp_workers[slot]);
    console_write("cycles=");
    console_u64(count);
    console_write(" offline=");
    console_u64(offline);
    console_write(" online=");
    console_u64(online_count);
    console_write(" peer_ipi_replies=");
    console_u64(pings);
    console_write(" cycles_since_boot=");
    console_u64(cpu_cycles);
    console_write(" free_pages_before=");
    console_u64(free_before);
    console_write(" after=");
    console_u64(free_after);
    console_write("\n");
}

static bool cpu_command(const char *line)
{
    const char *prefix = "cpu ";
    while (*prefix && *prefix == *line) {
        ++prefix;
        ++line;
    }
    if (*prefix) { return false; }
    enum { OFFLINE, ONLINE, CYCLE } action;
    const char *words[3] = {"offline ", "online ", "cycle "};
    for (action = OFFLINE; action <= CYCLE; ++action) {
        const char *word = words[action], *at = line;
        while (*word && *word == *at) {
            ++word;
            ++at;
        }
        if (!*word) {
            line = at;
            break;
        }
    }
    char affinity[24];
    unsigned length = 0, count = 1;
    while (line[length] && line[length] != ' ' && length + 1 < sizeof(affinity)) {
        affinity[length] = line[length];
        ++length;
    }
    affinity[length] = 0;
    if (action == CYCLE) {
        if (line[length] != ' ' || !app_args_uint(line + length + 1, 1000, &count) || !count) { action = CYCLE + 1; }
    } else if (line[length]) {
        action = CYCLE + 1;
    }
    unsigned mask = length ? select_workers(affinity) : 0;
    if (action > CYCLE || !mask || (mask & (mask - 1))) {
        console_write("Usage: cpu offline|online 0xAFFINITY | cpu cycle 0xAFFINITY 1..1000\n");
        return true;
    }
    unsigned slot = (unsigned)__builtin_ctz(mask);
    if (action == CYCLE) {
        cpu_cycle(slot, count);
    } else if (action == OFFLINE) {
        bool done = cpu_offline(slot);
        cpu_label(&smp_workers[slot]);
        console_write(done ? "offline (PSCI CPU_OFF).\n" : "offline unverified.\n");
    } else {
        bool done = cpu_online(slot);
        cpu_label(&smp_workers[slot]);
        console_write(done ? "back online.\n" : "online unverified.\n");
    }
    return true;
}

bool smp_command(const char *line, const void *dtb)
{
#ifdef OUROS_DEBUG_MEMORY
    if (smp_lock_debug_command(line)) { return true; }
#endif
    if (line[0] == 'c' && line[1] == 'p' && line[2] == 'u' && line[3] == ' ') {
        if (!discover(dtb)) { return true; }
        return cpu_command(line);
    }
    const char io_name[] = "smpio";
    unsigned io_char = 0;
    while (io_name[io_char] && line[io_char] == io_name[io_char]) { ++io_char; }
    if (!io_name[io_char] && !line[io_char]) {
        io_completion_info();
        return true;
    }
    enum {
        START,
        INFO,
        TEST,
        FAULT,
        STOP,
        PARK,
        SUBMIT,
        WAIT,
        CANCEL,
        IRQ,
        IPI,
        TLB,
        QUEUE,
        LOCK,
        MEMORY,
        MEMINFO,
        TIMER,
        COMMAND_COUNT
    };
    static const char *const commands[COMMAND_COUNT] = {
        "smpstart", "smpinfo", "smptest", "smpfault", "smpstop", "smppark", "smpsubmit",  "smpwait", "smpcancel",
        "smpirq",   "smpipi",  "smptlb",  "smpqueue", "smplock", "smpmem",  "smpmeminfo", "smptimer"};
    unsigned cmd = 0;
    const char *arg = line;
    for (; cmd < COMMAND_COUNT; ++cmd) {
        const char *name = commands[cmd];
        arg = line;
        while (*name && *name == *arg) {
            ++name;
            ++arg;
        }
        if (!*name && (!*arg || *arg == ' ')) { break; }
    }
    if (cmd == COMMAND_COUNT) { return false; }
    while (*arg == ' ') { ++arg; }
    bool targeted = cmd == START || cmd == PARK || cmd == FAULT || cmd == IPI;
    bool enable = arg[0] == 'o' && arg[1] == 'n' && !arg[2];
    bool disable = arg[0] == 'o' && arg[1] == 'f' && arg[2] == 'f' && !arg[3];
    bool map = cmd == TLB && arg[0] == 'm' && arg[1] == 'a' && arg[2] == 'p' && !arg[3];
    if (cmd == IRQ && !(enable || disable)) {
        console_write("Usage: smpirq on|off\n");
        return true;
    }
    if (cmd == TLB && *arg && !map) {
        console_write("Usage: smptlb [map]\n");
        return true;
    }
    unsigned rounds = cmd == QUEUE ? QUEUE_DEFAULT : cmd == MEMORY ? SMP_MEMORY_DEFAULT_ROUNDS : 1;
    if (cmd == MEMORY && *arg && (!app_args_uint(arg, SMP_MEMORY_MAX_ROUNDS, &rounds) || !rounds)) {
        console_write("Usage: smpmem [1..16]\n");
        return true;
    }
    bool park_only = cmd == STOP && arg[0] == 'p' && arg[1] == 'a' && arg[2] == 'r' && arg[3] == 'k' && !arg[4];
#ifdef OUROS_PI5
    if (cmd == STOP && !*arg) { park_only = true; }
#endif
    if (*arg && !targeted && cmd != IRQ && cmd != MEMORY && !map && !park_only &&
        ((cmd != SUBMIT && cmd != QUEUE) || !app_args_uint(arg, cmd == QUEUE ? QUEUE_LIMIT : MAX_ROUNDS, &rounds) ||
         !rounds)) {
        console_write("Invalid SMP arguments. smpsubmit accepts 1..1024 rounds, smpqueue accepts 1..256 jobs.\n");
        return true;
    }
    if (cmd == STOP) {
        if (park_only) {
            console_write(
                stop_resident_workers() ? "Secondary CPUs stopped; restart available.\n"
                                        : "Secondary CPU park or cleanup unverified.\n");
        } else {
            console_write(
                smp_shutdown() ? "Secondary CPU stacks released.\n" : "Some secondary CPU stacks are retained.\n");
        }
        return true;
    }
    if (cmd == WAIT || cmd == CANCEL) {
        collect_batch(cmd == CANCEL);
        return true;
    }
    if (batch_mask && cmd != INFO && cmd != MEMINFO && cmd != TIMER && cmd != IPI && (cmd != TLB || map)) {
        console_write("Secondary batch pending. Use smpwait or smpcancel.\n");
        return true;
    }
    if (cmd == START && !(mmu_enabled() && mmu_dma_compatible())) {
        console_write("Run mmuinit before smpstart.\n");
        return true;
    }
    if (!discover(dtb)) { return true; }
    unsigned mask = targeted ? select_workers(arg) : 0;
    if (targeted && !mask) {
        console_write("Unknown secondary CPU affinity. Use smpinfo and a hexadecimal value.\n");
        return true;
    }
    if (cmd == START) {
        pages_enable_smp();
        heap_enable_smp();
        unsigned count = 0;
        for (unsigned i = 0; i < worker_count; ++i) {
            struct smp_worker *w = &smp_workers[i];
            if (mask & (1u << i)) { (void)start_worker(w); }
            count += online(w);
        }
        console_write("Secondary CPUs online=");
        console_u64(count);
        console_write("\n");
        console_write(
            pages_lock_atomic() ? "PMM lock: exclusive monitor on a write-back word.\n"
                                : "PMM lock: bakery (uncached profile).\n");
    } else if (cmd == INFO) {
        information();
    } else if (cmd == PARK) {
        park_workers(mask, true);
    } else if (cmd == FAULT) {
        test_fault(mask);
    } else if (cmd == IRQ) {
        irq_mode(enable);
    } else if (cmd == TIMER) {
        timer_information();
    } else if (cmd == MEMORY) {
        test_memory(rounds);
    } else if (cmd == MEMINFO) {
        memory_info();
    } else if (cmd == IPI || cmd == TLB) {
        ipi_test(cmd == IPI && *arg ? mask : resident_mask(), cmd == IPI ? IPI_PING : map ? IPI_MAP : IPI_TLB);
    } else if (submit_batch(cmd == LOCK ? 0 : rounds, cmd == QUEUE || cmd == LOCK)) {
        if (cmd == TEST || cmd == LOCK) {
            collect_batch(false);
        } else if (cmd == QUEUE) {
            console_write("Secondary queue submitted. Use smpwait or smpcancel.\n");
        } else {
            console_write("Secondary batch submitted. Use smpwait or smpcancel.\n");
        }
    }
    return true;
}
