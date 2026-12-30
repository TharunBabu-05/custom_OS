#include "irq.h"
#include "bcm2836_irq.h"
#include "flight.h"
#include "gic.h"
#include "irq_probe.h"
#include "irq_work.h"
#include "tick.h"
#include "mmu.h"
#include "console.h"
#include "cpu.h"
#include "cpu_idle.h"
#include "resources.h"
#include "smp.h"
#include "lockup.h"
#ifdef OUROS_PI5
#include "rp1_probe.h"
#endif
static bool same(const char *a, const char *b);
static struct gic_state controller;
static struct bcm2836_irq_state bcm_ctrl;
static bool bcm_local;
static struct tick_state tick;
static uint64_t idle_compare, process_compare;
/* Tickless idle (task 543): every timer interrupt, and the idle waits that
 * suppressed the periodic tick for lack of anything to poll. */
static uint64_t timer_irqs, tickless_idles;
static bool process_tickless;
static struct {
    uint64_t arms, expiries, cancels, max_delay;
} idle_stats;
static struct {
    uint64_t arms, expiries, before_tick, max_delay;
} process_stats;
static const char *board;
static uintptr_t dtb;
static bool running, failed;
static uint64_t unexpected, spurious, early;
static unsigned last_unexpected;
static struct irq_work peripheral;
static volatile bool deferred_ready;
static struct irq_probe probe;
static unsigned probe_events;
static unsigned sgi_ticket;
static struct gic_spi_route serial_route;
static unsigned serial_ticket;
static int serial_worker = -1;
static uint8_t serial_target;
static bool serial_active;
static bool worker_probe_retained;
extern uint64_t irq_test_registers(uint64_t duration_ticks);
#ifdef OUROS_LOCKUP
/* The lockup detector records who masked interrupts (task 585). The
 * sanitizer hooks call irq_save, so the record is never instrumented. */
#define MASK_RECORD __attribute__((no_sanitize_address, no_sanitize_thread))
#else
#define MASK_RECORD
#endif
MASK_RECORD uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("mrs %0, daif; msr daifset, #2; isb" : "=r"(flags)::"memory");
#ifdef OUROS_LOCKUP
    unsigned slot = smp_current_slot();
    if (slot < SMP_WORKER_LIMIT + 1) {
        struct lockup_mask *m = &lockup_masks[slot];
        uint64_t pc = (uintptr_t)__builtin_return_address(0) - 4, fp = (uintptr_t)__builtin_frame_address(0);
        m->last_pc = pc;
        m->last_fp = fp;
        if (!(flags & 0x80)) {
            m->vector = 0;
            m->fp = fp;
            m->pc = pc;
        }
    }
#endif
    return flags;
}
MASK_RECORD void irq_restore(uint64_t flags)
{
    if (!(flags & 0x80)) {
#ifdef OUROS_LOCKUP
        unsigned slot = smp_current_slot();
        if (slot < SMP_WORKER_LIMIT + 1) { lockup_masks[slot].pc = 0; }
#endif
        __asm__ volatile("msr daifclr, #2; isb" ::: "memory");
    } else {
        __asm__ volatile("msr daifset, #2; isb" ::: "memory");
    }
}
static bool read32(void *ctx, bool cpu, unsigned offset, uint32_t *out)
{
    (void)ctx;
    const struct gic_description *d = &controller.description;
    uint64_t base = cpu ? d->cpu : d->distributor;
    uint32_t span = cpu ? d->cpu_span : d->distributor_span;
    if (!out || (offset & 3) || span < 4 || offset > span - 4) { return false; }
    __asm__ volatile("dmb sy" ::: "memory");
    *out = *(volatile uint32_t *)(uintptr_t)(base + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return true;
}
static bool write32(void *ctx, bool cpu, unsigned offset, uint32_t value)
{
    (void)ctx;
    const struct gic_description *d = &controller.description;
    uint64_t base = cpu ? d->cpu : d->distributor;
    uint32_t span = cpu ? d->cpu_span : d->distributor_span;
    if ((offset & 3) || span < 4 || offset > span - 4) { return false; }
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
static void write32_mmio(uintptr_t base, unsigned offset, uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint32_t read32_mmio(uintptr_t base, unsigned offset)
{
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t v = *(volatile uint32_t *)(base + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}
static uint32_t bcm_read32(void *ctx, unsigned offset)
{
    (void)ctx;
    return read32_mmio(bcm_ctrl.description.base ? bcm_ctrl.description.base : BCM2836_LOCAL_BASE, offset);
}
static void bcm_write32(void *ctx, unsigned offset, uint32_t value)
{
    (void)ctx;
    write32_mmio(bcm_ctrl.description.base ? bcm_ctrl.description.base : BCM2836_LOCAL_BASE, offset, value);
}
void irq_setup(const char *name, uintptr_t blob)
{
    board = name;
    dtb = blob;
}
void irq_fatal_stop(void)
{
    __asm__ volatile("msr daifset, #2; isb" ::: "memory");
    if (running) { timer_local_control(0); }
    running = false;
    lockup_arm(false);
}
bool irq_console_interrupts(void) { return serial_active && serial_worker < 0; }
bool irq_timer_running(void)
{
    uint64_t f = irq_save();
    bool value = running;
    irq_restore(f);
    return value;
}
uint64_t irq_timer_delivered(void)
{
    uint64_t f = irq_save(), value = tick.delivered;
    irq_restore(f);
    return value;
}
uint64_t irq_timer_interrupts(void)
{
    uint64_t flags = irq_save(), value = timer_irqs;
    irq_restore(flags);
    return value;
}
struct irq_counters irq_read_counters(void)
{
    uint64_t saved = irq_save();
    struct irq_counters snapshot = {tick.delivered, tick.late, unexpected, running};
    irq_restore(saved);
    return snapshot;
}
const struct gic_state *irq_claim_sgi(void)
{
    if (!controller.ready || failed || !gic_sgi_target(&controller)) { return NULL; }
    if (!sgi_ticket) {
        const struct resource_range claim = {RESOURCE_IRQ, controller.description.distributor, GIC_WORK_SGI, 1};
        sgi_ticket = resource_acquire("smp-ipi", &claim, 1);
    }
    return sgi_ticket ? &controller : NULL;
}
bool irq_release_sgi(void)
{
    if (sgi_ticket && !resource_release(sgi_ticket)) { return false; }
    sgi_ticket = 0;
    return true;
}
static bool initialize(void)
{
    (void)irq_save();
    if (controller.attempted) {
        console_write(
            controller.ready && !failed ? "IRQ controller already initialized.\n"
                                        : "IRQ initialization already attempted/failed; reboot before retry.\n");
        return controller.ready && !failed;
    }
    if (cpu_el() != 1 || !mmu_dma_compatible()) {
        console_write("IRQ init refused: requires EL1 and a verified memory profile.\n");
        return false;
    }
    if (same(board, "rpi_zero2w")) {
        struct bcm2836_irq_description bdesc;
        if (!bcm2836_irq_discover(board, (const void *)dtb, 0x200000, &bdesc)) {
            console_write("IRQ init refused: unsupported BCM2836 local timer profile.\n");
            return false;
        }
        const struct resource_range claim = {RESOURCE_MMIO, 0, bdesc.base, bdesc.span};
        if (!resource_acquire("bcm2836-timer", &claim, 1)) {
            console_write("IRQ init refused: resource claim unavailable.\n");
            return false;
        }
        timer_local_select_virtual(false);
        timer_local_control(0);
        controller.description.timer_irq = bdesc.timer_irq;
        controller.attempted = true;
        const struct bcm2836_irq_io bio = {NULL, bcm_read32, bcm_write32};
        bcm_local = bcm2836_irq_init(&bcm_ctrl, &bdesc, &bio);
        controller.ready = bcm_local;
        console_write("BCM2836 local IRQ initialization: ");
        console_write(bcm_local ? "ready" : "failed");
        console_write(" timer_INTID=");
        console_u64(bdesc.timer_irq);
        console_write(". CPU IRQ stays masked until timerstart.\n");
        return bcm_local;
    }
    struct gic_description description;
    if (!gic_discover(board, (const void *)dtb, 0x200000, &description)) {
        console_write("IRQ init refused: unsupported DT GICv2/timer profile.\n");
        return false;
    }
    const struct resource_range claims[] = {
        {RESOURCE_MMIO, 0, description.distributor, description.distributor_span},
        {RESOURCE_MMIO, 0, description.cpu, description.cpu_span},
        {RESOURCE_IRQ, description.distributor, description.timer_irq, 1}};
    if (!resource_acquire("gic-timer", claims, 3)) {
        console_write("IRQ init refused: resource claim unavailable.\n");
        return false;
    }
    timer_local_select_virtual(description.timer_irq == 27);
    timer_local_control(0);
    controller.description = description;
    const struct gic_io io = {NULL, read32, write32};
    enum gic_result r = gic_initialize(&controller, &description, &io);
    console_write("GICv2 initialization: ");
    console_write(gic_error(r));
    console_write(" timer_INTID=");
    console_u64(description.timer_irq);
    console_write(". CPU IRQ stays masked until timerstart.\n");
    return r == GIC_OK;
}
static bool start(void)
{
    (void)irq_save();
    if (running) {
        console_write("Timer already running.\n");
        __asm__ volatile("msr daifclr, #2; isb" ::: "memory");
        return true;
    }
    if (!controller.ready || failed) {
        console_write("Timer start refused: run irqinit successfully first; reboot after an IRQ fault.\n");
        return false;
    }
    if (!tick_init(timer_frequency(), 100, timer_ticks(), &tick)) {
        console_write("Timer start refused: unsupported counter frequency/deadline.\n");
        return false;
    }
    idle_compare = process_compare = 0;
    process_tickless = false;
    idle_stats.arms = idle_stats.expiries = idle_stats.cancels = idle_stats.max_delay = 0;
    process_stats.arms = process_stats.expiries = process_stats.before_tick = process_stats.max_delay = 0;
    timer_local_control(0);
    timer_local_deadline(tick.deadline);
    if (bcm_local ? !bcm2836_irq_timer_enable(&bcm_ctrl, true) : (gic_timer_enable(&controller) != GIC_OK)) {
        failed = true;
        console_write("Timer PPI enable failed; IRQs remain masked.\n");
        return false;
    }
    running = true;
    lockup_arm(true);
    timer_local_control(1);
    __asm__ volatile("msr daifclr, #2; isb" ::: "memory");
    console_write("Periodic physical timer started: requested_hz=100; CPU IRQ unmasked.\n");
    return true;
}
static bool serial_stop(void)
{
    if (!serial_ticket) { return true; }
    uart_rx_interrupt_mask();
    serial_active = false;
    if (serial_worker >= 0) {
        if (gic_mask_line(&controller, serial_route.intid) != GIC_OK) {
            failed = true;
            irq_fatal_stop();
            return false;
        }
        if (!smp_spi_unbind((unsigned)serial_worker)) { return false; }
        serial_worker = -1;
        serial_target = 0;
    }
    uart_rx_interrupt_enable(false);
    if (gic_spi_release(&controller, &serial_route) != GIC_OK) {
        failed = true;
        irq_fatal_stop();
        return false;
    }
    if (!resource_release(serial_ticket)) { return false; }
    serial_ticket = 0;
    return true;
}
bool irq_release_worker_serial(unsigned worker_mask)
{
    uint64_t flags = irq_save();
    bool clean = serial_worker < 0 || !(worker_mask & (1u << (unsigned)serial_worker)) || serial_stop();
    if (!failed) { irq_restore(flags); }
    return clean;
}
bool irq_worker_close(struct irq_worker_route *route, bool source_quiescent)
{
    if (!route->ticket) { return true; }
    uint64_t flags = irq_save();
    bool clean = controller.ready;
    if (clean && route->bound) {
        clean = gic_mask_line(&controller, route->saved.intid) == GIC_OK && smp_spi_unbind(route->worker);
        if (clean) { route->bound = false; }
    }
    clean = clean && source_quiescent;
    if (clean && route->saved.intid) {
        clean = gic_spi_release(&controller, &route->saved) == GIC_OK;
        if (clean) { route->saved.intid = 0; }
    }
    if (clean) {
        clean = resource_release(route->ticket);
        if (clean) { *route = (struct irq_worker_route){0}; }
    }
    if (!controller.ready) {
        failed = true;
        irq_fatal_stop();
    }
    if (!failed) { irq_restore(flags); }
    return clean;
}
bool irq_worker_open(
    struct irq_worker_route *route, const char *owner, unsigned id, const char *affinity, bool edge,
    bool (*ack)(void *), void *context)
{
    uint64_t flags = irq_save();
    uint8_t target;
    int worker = smp_spi_select(affinity, &target);
    if (!running || failed || (flags & 0x80) || route->ticket || worker < 0 || !id) {
        irq_restore(flags);
        return false;
    }
    const struct resource_range claim = {RESOURCE_IRQ, controller.description.distributor, id, 1};
    route->ticket = resource_acquire(owner, &claim, 1);
    if (!route->ticket) {
        irq_restore(flags);
        return false;
    }
    route->worker = (unsigned)worker;
    bool claimed = gic_spi_claim_worker(&controller, id, target, edge, &route->saved) == GIC_OK;
    route->bound = claimed && smp_spi_bind(route->worker, id, true, ack, context);
    bool ready = route->bound && gic_spi_enable(&controller, &route->saved) == GIC_OK;
    if (!ready) { (void)irq_worker_close(route, true); }
    if (!failed) { irq_restore(flags); }
    return ready;
}
bool irq_peripheral_open(
    struct irq_peripheral_route *route, const char *owner, unsigned id, bool edge, bool (*ack)(void *),
    void (*deferred)(void *), void *context)
{
    if (!route || !owner || !*owner || !ack || id < 32 || route->ticket) { return false; }
    uint64_t flags = irq_save();
    if (!running || failed || (flags & 0x80)) {
        irq_restore(flags);
        return false;
    }
    const struct resource_range claim = {RESOURCE_IRQ, controller.description.distributor, id, 1};
    route->ticket = resource_acquire(owner, &claim, 1);
    if (!route->ticket) {
        irq_restore(flags);
        return false;
    }
    enum gic_result status =
        edge ? gic_spi_claim_edge(&controller, id, &route->saved) : gic_spi_claim(&controller, id, &route->saved);
    if (status == GIC_OK) {
        route->intid = id;
        route->bound = irq_work_bind(&peripheral, id, ack, deferred, context);
    }
    bool ready = status == GIC_OK && route->bound && gic_spi_enable(&controller, &route->saved) == GIC_OK;
    if (!ready) { (void)irq_peripheral_close(route, true); }
    if (!failed) { irq_restore(flags); }
    return ready;
}
bool irq_peripheral_close(struct irq_peripheral_route *route, bool source_quiescent)
{
    if (!route || !route->ticket) { return true; }
    uint64_t flags = irq_save();
    bool clean = controller.ready;
    if (clean && route->saved.intid) { clean = gic_mask_line(&controller, route->saved.intid) == GIC_OK; }
    clean = clean && source_quiescent;
    if (clean && route->bound) {
        clean = irq_work_unbind(&peripheral, route->intid);
        if (clean) { route->bound = false; }
    }
    if (clean && route->saved.intid) {
        clean = gic_spi_release(&controller, &route->saved) == GIC_OK;
        if (clean) { route->saved.intid = 0; }
    }
    if (clean) {
        clean = resource_release(route->ticket);
        if (clean) { *route = (struct irq_peripheral_route){0}; }
    }
    if (!controller.ready) {
        failed = true;
        irq_fatal_stop();
    }
    if (!failed) { irq_restore(flags); }
    return clean;
}
bool irq_ensure_periodic(void) { return irq_timer_running() || (initialize() && start()); }
static void stop(void)
{
    (void)irq_save();
    timer_local_control(0);
    running = false;
    lockup_arm(false);
    if (!serial_stop()) { console_write("UART RX IRQ release failed.\n"); }
    if (bcm_local) {
        if (!bcm2836_irq_timer_enable(&bcm_ctrl, false)) { failed = true; }
    } else if (controller.attempted && gic_timer_disable(&controller) != GIC_OK) {
        failed = true;
    }
}
static uint64_t next_compare(void);
void irq_idle_wait(uint64_t saved, uint64_t deadline, bool poll)
{
    if (!running || (saved & 0x80) || (deadline && deadline <= timer_ticks())) { return; }
    /* With console input on its IRQ and nothing to poll or transmit, stop
     * the periodic tick: sleep until the next deadline, an interrupt, or at
     * most one second (task 543). */
    if (!poll && serial_active && serial_worker < 0 && !uart_tx_status().pending) {
        uint64_t longest = timer_ticks() + tick.frequency;
        if (!deadline || deadline > longest) { deadline = longest; }
        ++tickless_idles;
    }
    if (deadline && (!poll || deadline < tick.deadline)) {
        idle_compare = deadline;
        ++idle_stats.arms;
        timer_local_deadline(deadline);
    }
    /* A pending IRQ wakes WFI with DAIF.I set. Unmask after WFI so the
     * handler cannot consume the only wakeup before the CPU goes to sleep. */
    uint64_t wake = next_compare(), now = timer_ticks();
    enum idle_state state = cpu_idle_choose(0, wake > now ? wake - now : 0);
    cpu_idle_enter(0, state);
    if (state != IDLE_SUSPEND || !smp_idle_suspend()) { __asm__ volatile("dsb sy; wfi" ::: "memory"); }
    cpu_idle_leave(0);
    lockup_progress();
    irq_restore(saved);
    (void)irq_save();
    if (idle_compare) {
        idle_compare = 0;
        ++idle_stats.cancels;
        /* Ticks missed while woken early by another IRQ were suppressed,
         * not late. */
        uint64_t now = timer_ticks();
        if (running && now >= tick.deadline) { (void)tick_suppress(&tick, now); }
        if (running) { timer_local_deadline(next_compare()); }
    }
}

static uint64_t next_compare(void)
{
    if (idle_compare) { return idle_compare; }
    if (process_tickless && process_compare) { return process_compare; }
    return process_compare && process_compare < tick.deadline ? process_compare : tick.deadline;
}
static void set_process_compare(uint64_t deadline, bool tickless)
{
    if (!running || (deadline == process_compare && tickless == process_tickless)) { return; }
    uint64_t previous = next_compare();
    if (process_tickless && !tickless) { (void)tick_suppress(&tick, timer_ticks()); }
    process_compare = deadline;
    process_tickless = tickless;
    uint64_t next = next_compare();
    if (next != previous) { timer_local_deadline(next); }
    if (deadline) { ++process_stats.arms; }
}
void irq_process_deadline(uint64_t deadline) { set_process_compare(deadline, false); }
void irq_process_tickless(uint64_t deadline) { set_process_compare(deadline, deadline != 0); }
static bool timer_interrupt(unsigned *events)
{
    /* Deassert the PPI before EOI, then program the next comparator. */
    timer_local_control(2);
    ++timer_irqs;
    lockup_tick();
    uint64_t now = timer_ticks();
    enum tick_result result;
    if (idle_compare) {
        if (now < idle_compare) {
            result = TICK_EARLY;
        } else {
            uint64_t delay = now - idle_compare;
            if (delay > idle_stats.max_delay) { idle_stats.max_delay = delay; }
            ++idle_stats.expiries;
            idle_compare = 0;
            result = tick_suppress(&tick, now);
            if (result == TICK_EARLY) { result = TICK_OK; }
        }
    } else {
        bool expired = process_compare && now >= process_compare;
        if (expired) {
            uint64_t delay = now - process_compare;
            if (delay > process_stats.max_delay) { process_stats.max_delay = delay; }
            ++process_stats.expiries;
            if (now < tick.deadline) { ++process_stats.before_tick; }
            process_compare = 0;
            if (events) { *events |= IRQ_PROCESS_DEADLINE; }
        }
        result = process_tickless ? tick_suppress(&tick, now) : tick_advance(&tick, now);
        if (!process_tickless && result == TICK_OK && events) { *events |= IRQ_PERIODIC_TICK; }
        if (result == TICK_EARLY && expired) { result = TICK_OK; }
    }
    if (result != TICK_OK && result != TICK_EARLY) { return false; }
    if (result == TICK_EARLY) { ++early; }
    timer_local_deadline(next_compare());
    timer_local_control(1);
    uart_tx_service(); /* console transmit ring (task 525) */
    return true;
}

bool irq_dispatch(unsigned *timer_events)
{
    if (timer_events) { *timer_events = 0; }
    if (!controller.ready || failed) {
        irq_fatal_stop();
        failed = true;
        return false;
    }
    if (bcm_local) {
        uint32_t pending = 0;
        if (!bcm2836_irq_pending(&bcm_ctrl, &pending)) {
            failed = true;
            irq_fatal_stop();
            return false;
        }
        if (!pending) {
            ++spurious;
            return true;
        }
        if (flight_active()) { flight_record(FLIGHT_IRQ, timer_ticks(), controller.description.timer_irq, pending, 0); }
        bool good = true;
        if (pending & BCM2836_CNTPNSIRQ_BIT) { good = running && timer_interrupt(timer_events); }
        uint32_t extra = pending & ~BCM2836_CNTPNSIRQ_BIT;
        if (extra) {
            ++unexpected;
            last_unexpected = extra;
            bcm_write32(
                NULL, BCM2836_CORE0_TIMER_IRQCNTL,
                (bcm_read32(NULL, BCM2836_CORE0_TIMER_IRQCNTL) & ~BCM2836_TIMER_IRQ_MASK) |
                    (running ? BCM2836_CNTPNSIRQ_BIT : 0u));
        }
        if (!good) {
            timer_local_control(0);
            running = false;
            failed = true;
            irq_fatal_stop();
            return false;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        return true;
    }
    for (unsigned n = 0; n < 16; ++n) {
        uint32_t raw;
        if (gic_ack(&controller, &raw) != GIC_OK) { break; }
        unsigned id = raw & 1023;
        if (id >= 1020) {
            ++spurious;
            return !failed;
        }
        if (flight_active()) { flight_record(FLIGHT_IRQ, timer_ticks(), id, 0, 0); }
        bool good = false;
        if (id == controller.description.timer_irq && running) {
            good = timer_interrupt(timer_events);
        } else if (serial_active && serial_worker < 0 && id == serial_route.intid) {
            uart_rx_interrupt(false);
            if (process_tickless) {
                if (timer_events) { *timer_events |= IRQ_USER_WAKE; }
                smp_user_console_wake();
            }
            good = true;
        } else if (id == GIC_WORK_SGI && sgi_ticket) { /* a worker returned early (task 582) */
            if (timer_events) { *timer_events |= IRQ_ROUND_RETURN; }
            good = true;
        } else {
            enum irq_work_result result = irq_work_receive(&peripheral, id);
            if (result == IRQ_WORK_QUEUED) {
                deferred_ready = true;
                good = true;
            } else if (result == IRQ_WORK_HANDLED) {
                good = true;
            } else if (result == IRQ_WORK_MASK) {
                good = gic_mask_line(&controller, id) == GIC_OK;
            } else {
                ++unexpected;
                last_unexpected = id;
                good = gic_mask_unexpected(&controller, id) == GIC_OK;
            }
        }
        if (!good) {
            timer_local_control(0);
            running = false;
            failed = true;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        if (gic_eoi(&controller, raw) != GIC_OK) { failed = true; }
        if (failed) { break; }
    }
    irq_fatal_stop();
    failed = true;
    return false;
}
void irq_run_deferred(void)
{
    if (!deferred_ready) { return; }
    void *context = 0;
    uint64_t flags = irq_save();
    if (flags & 0x80) { return; }
    irq_deferred_fn fn = irq_work_take(&peripheral, &context);
    if (!fn) { deferred_ready = false; }
    irq_restore(flags);
    if (fn) { fn(context); }
}
static void probe_done(void *context)
{
    (void)context;
    ++probe_events;
}
static bool ack_edge(void *context)
{
    (void)context;
    return true;
} /* IAR consumes the synthetic edge. */

static unsigned rp1_test_intid(void)
{
#ifdef OUROS_PI5
    struct rp1_topology topology;
    struct rp1_mip mip;
    if (!rp1_topology_read((const void *)dtb, 0x200000, &topology) ||
        !rp1_mip_describe((const void *)dtb, 0x200000, topology.msi_parent, &mip) || mip.vectors != 64 ||
        mip.data_offset) {
        return 0;
    }
    return mip.first_intid + 63; /* The endpoint has sources 0..60. */
#else
    return 223; /* Same unused test INTID on the supported QEMU virt profile. */
#endif
}
static void worker_peripheral_test(bool edge, const char *affinity)
{
    uint8_t destination;
    int selected = smp_spi_select(affinity, &destination);
    if (worker_probe_retained || selected < 0 || !irq_timer_running()) {
        console_write("Worker IRQ test requires a running timer and a routed secondary CPU.\n");
        return;
    }
    unsigned worker = (unsigned)selected;
    struct irq_probe source = {0};
    if (edge) {
        source.intid = rp1_test_intid();
    } else if (!irq_probe_discover(board, (const void *)dtb, 0x200000, &source)) {
        source.intid = 0;
    }
    if (!source.intid || (!edge && !irq_probe_available(&source))) {
        console_write("Worker IRQ test source unavailable or busy.\n");
        return;
    }
    const struct resource_range claims[] = {
        {RESOURCE_IRQ, controller.description.distributor, source.intid, 1}, {RESOURCE_MMIO, 0, source.base, 0x1000}};
    uint64_t flags = irq_save();
    unsigned ticket = resource_acquire("smp-spi-test", claims, edge ? 1 : 2);
    if (!ticket) {
        irq_restore(flags);
        console_write("Worker IRQ test claim unavailable.\n");
        return;
    }
    static struct irq_probe worker_probe;
    worker_probe = source;
    struct gic_spi_route route;
    enum gic_result status = gic_spi_claim_worker(&controller, source.intid, destination, edge, &route);
    bool claimed = status == GIC_OK;
    bool bound = claimed && smp_spi_bind(worker, source.intid, false, edge ? ack_edge : irq_probe_ack, &worker_probe);
    bool armed = false;
    uint64_t before = tick.delivered;
    if (bound) {
        if (edge) { status = gic_spi_test_pending(&controller, &route); }
        if (status == GIC_OK) { status = gic_spi_enable(&controller, &route); }
        if (status == GIC_OK && !edge) {
            irq_probe_arm(&worker_probe);
            armed = true;
        }
    }
    irq_restore(flags);
    if (bound && status == GIC_OK) {
        uint64_t started = timer_ticks(), limit = timer_frequency() * 4;
        while (timer_ticks() - started < limit) {
            if (smp_spi_read(worker).received && irq_timer_delivered() != before) { break; }
            __asm__ volatile("yield");
        }
    }
    flags = irq_save();
    bool clean = controller.ready && (!claimed || gic_mask_line(&controller, source.intid) == GIC_OK);
    if (bound) { clean = clean && smp_spi_unbind(worker); }
    if (clean && armed) { irq_probe_restore(&worker_probe); }
    if (clean && claimed) { clean = gic_spi_release(&controller, &route) == GIC_OK; }
    if (clean) {
        clean = resource_release(ticket);
    } else {
        worker_probe_retained = true;
    }
    struct smp_spi_result result = bound ? smp_spi_read(worker) : (struct smp_spi_result){0};
    uint64_t ticks = tick.delivered - before;
    if (controller.ready) {
        irq_restore(flags);
    } else {
        irq_fatal_stop();
        failed = true;
    }
    console_write("Worker SPI ");
    console_write(edge ? "edge" : "level");
    console_write(" cpu=");
    console_write(affinity);
    console_write(" intid=");
    console_u64(source.intid);
    console_write(" target=");
    console_hex(destination);
    console_write(" received=");
    console_u64(result.received);
    console_write(" errors=");
    console_u64(result.errors);
    console_write(" timer_delta=");
    console_u64(ticks);
    console_write("\n");
    console_write(
        bound && status == GIC_OK && clean && result.received == 1 && !result.errors && ticks
            ? "PASS: worker SPI acknowledged and route restored.\n"
            : "FAIL: worker SPI probe or restoration.\n");
}

static void peripheral_test(bool edge)
{
    if (edge) {
        probe.intid = rp1_test_intid();
    } else if (!irq_probe_discover(board, (const void *)dtb, 0x200000, &probe)) {
        probe.intid = 0;
    }
    if (!probe.intid) {
        console_write("Peripheral IRQ test unavailable for this device tree.\n");
        return;
    }
    uint64_t flags = irq_save();
    if (!running || failed || (flags & 0x80)) {
        irq_restore(flags);
        console_write("Peripheral IRQ test requires a running timer.\n");
        return;
    }
    if (!edge && !irq_probe_available(&probe)) {
        irq_restore(flags);
        console_write("Peripheral IRQ test refused: source busy.\n");
        return;
    }
    const struct resource_range claims[] = {
        {RESOURCE_IRQ, controller.description.distributor, probe.intid, 1}, {RESOURCE_MMIO, 0, probe.base, 0x1000}};
    unsigned ticket = resource_acquire("irq-test", claims, edge ? 1 : 2);
    if (!ticket) {
        irq_restore(flags);
        console_write("Peripheral IRQ test refused: resource claim unavailable.\n");
        return;
    }
    struct gic_spi_route route;
    enum gic_result status =
        edge ? gic_spi_claim_edge(&controller, probe.intid, &route) : gic_spi_claim(&controller, probe.intid, &route);
    if (status != GIC_OK) {
        if (!controller.ready) {
            irq_fatal_stop();
            failed = true;
        } else {
            (void)resource_release(ticket);
            irq_restore(flags);
        }
        console_write("Peripheral SPI claim refused: ");
        console_write(gic_error(status));
        console_write("\n");
        return;
    }
    if (!irq_work_bind(&peripheral, probe.intid, edge ? ack_edge : irq_probe_ack, probe_done, &probe)) {
        if (gic_spi_release(&controller, &route) != GIC_OK) {
            irq_fatal_stop();
            failed = true;
        } else {
            (void)resource_release(ticket);
            irq_restore(flags);
        }
        console_write("Peripheral IRQ test refused: registry unavailable.\n");
        return;
    }
    uint64_t before = tick.delivered, received = peripheral.received;
    probe_events = 0;
    status = gic_spi_enable(&controller, &route);
    if (status == GIC_OK) {
        if (edge) {
            status = gic_spi_test_pending(&controller, &route);
        } else {
            irq_probe_arm(&probe);
        }
    }
    irq_restore(flags);
    if (status == GIC_OK) {
        uint64_t start = timer_ticks(), limit = timer_frequency() * 4;
        while (timer_ticks() - start < limit) {
            irq_run_deferred();
            if (probe_events && irq_timer_delivered() != before) { break; }
        }
    }
    (void)irq_save();
    if (!edge && status == GIC_OK) { irq_probe_restore(&probe); }
    bool clean = gic_spi_release(&controller, &route) == GIC_OK;
    if (!clean) {
        irq_fatal_stop();
        failed = true;
    }
    if (!failed) { irq_restore(flags); }
    for (unsigned i = 0; i < IRQ_WORK_PENDING_MAX; ++i) { irq_run_deferred(); }
    (void)irq_save();
    if (!irq_work_unbind(&peripheral, probe.intid)) { clean = false; }
    uint64_t ticks = tick.delivered - before, handled = peripheral.received - received;
    clean = clean && !failed;
    if (clean) { clean = resource_release(ticket); }
    if (!failed) { irq_restore(flags); }

    console_write("Peripheral IRQ source=");
    console_write(
        edge                                    ? "GIC software edge"
            : probe.kind == IRQ_PROBE_BCM_TIMER ? "BCM system timer compare 3"
                                                : "PL031 alarm");
    console_write(" intid=");
    console_u64(probe.intid);
    console_write(" received=");
    console_u64(handled);
    console_write(" deferred=");
    console_u64(probe_events);
    console_write(" timer_delta=");
    console_u64(ticks);
    console_write("\n");
    console_write(
        status == GIC_OK && clean && handled == 1 && probe_events == 1 && ticks
            ? "PASS: peripheral IRQ acknowledged, deferred outside IRQ, timer still running.\n"
            : "FAIL: peripheral IRQ test could not complete.\n");
}
static void info(void)
{
    uint64_t flags = irq_save();
    struct tick_state t = tick;
    struct gic_state g = controller;
    bool active = running, error = failed;
    uint64_t bad = unexpected, empty = spurious, e = early, ctl = timer_local_status();
    irq_restore(flags);
    console_write("IRQ controller: ");
    console_write(
        !controller.attempted ? "not initialized"
            : bcm_local       ? "BCM2836 local ready"
            : g.ready         ? "GICv2 ready"
                              : gic_error(g.result));
    console_write(" fault=");
    console_write(error ? "yes" : "no");
    console_write("\nPIDR2=");
    console_hex(g.pidr2);
    console_write(" TYPER=");
    console_hex(g.typer);
    console_write(" CPU_targets=");
    console_hex(g.cpu_targets);
    console_write(" PMR=");
    console_hex(g.priority_mask);
    console_write(" distributor=");
    console_hex(g.description.distributor);
    console_write(" cpu_interface=");
    console_hex(g.description.cpu);
    console_write("\nTimer: ");
    console_write(active ? "running" : "stopped");
    console_write(" CPU_IRQ=");
    console_write(flags & 0x80 ? "masked" : "unmasked");
    console_write(" INTID=");
    console_u64(g.description.timer_irq);
    console_write(" CNTP_CTL=");
    console_hex(ctl);
    console_write("\nfrequency=");
    console_u64(t.frequency);
    console_write(" period_ticks=");
    console_u64(t.period);
    console_write(" delivered=");
    console_u64(t.delivered);
    console_write(" elapsed_periods=");
    console_u64(t.periods);
    console_write(" skipped=");
    console_u64(t.late);
    console_write("\nacknowledgements=");
    console_u64(g.acknowledgements);
    console_write(" completions=");
    console_u64(g.completions);
    console_write(" special/spurious=");
    console_u64(empty);
    console_write(" unexpected=");
    console_u64(bad);
    console_write(" last_unexpected=");
    console_u64(last_unexpected);
    console_write(" early=");
    console_u64(e);
    flags = irq_save();
    uint64_t received = peripheral.received, serviced = peripheral.serviced, overflow = peripheral.overflow,
             stuck = peripheral.stuck;
    irq_restore(flags);
    console_write("\nperipheral_received=");
    console_u64(received);
    console_write(" deferred=");
    console_u64(serviced);
    console_write(" overflow=");
    console_u64(overflow);
    console_write(" stuck=");
    console_u64(stuck);
    console_write("\n");
}
static void test(void)
{
    if (!irq_timer_running()) {
        console_write("Timer test unavailable: run irqinit then timerstart.\n");
        return;
    }
    uint64_t flags = irq_save(), before = tick.delivered;
    irq_restore(flags);
    uint64_t hz = timer_frequency();
    uint64_t registers = irq_test_registers(hz / 10);
    uint64_t begin = timer_ticks();
    unsigned loops = 0;
    while (timer_ticks() - begin < hz / 2 && ++loops < 10000000) { __asm__ volatile("nop"); }
    flags = irq_save();
    uint64_t after = tick.delivered;
    bool good = !registers && running && !failed && after - before >= 5 && timer_ticks() - begin >= hz / 4;
    irq_restore(flags);
    console_write(
        good
            ? "PASS: periodic timer IRQs delivered; asynchronous GPR/SP/NZCV sentinels preserved and foreground responsive.\n"
            : "FAIL: timer IRQ delivery/register return/deadline.\n");
}
static void deadline_info(void)
{
    uint64_t flags = irq_save();
    uint64_t arms = idle_stats.arms, expiries = idle_stats.expiries, cancels = idle_stats.cancels;
    uint64_t skipped = tick.suppressed, delay = idle_stats.max_delay, frequency = tick.frequency;
    uint64_t active_arms = process_stats.arms, active_expiries = process_stats.expiries,
             active_delay = process_stats.max_delay;
    uint64_t before_tick = process_stats.before_tick;
    irq_restore(flags);
    console_write("Idle deadlines arms=");
    console_u64(arms);
    console_write(" expiries=");
    console_u64(expiries);
    console_write(" cancels=");
    console_u64(cancels);
    console_write(" suppressed_ticks=");
    console_u64(skipped);
    console_write(" max_late_counter_ticks=");
    console_u64(delay);
    console_write(" counter_hz=");
    console_u64(frequency);
    console_write("\n");
    console_write("Active deadlines arms=");
    console_u64(active_arms);
    console_write(" expiries=");
    console_u64(active_expiries);
    console_write(" before_tick=");
    console_u64(before_tick);
    console_write(" max_late_counter_ticks=");
    console_u64(active_delay);
    console_write("\n");
    flags = irq_save();
    uint64_t interrupts = timer_irqs, tickless = tickless_idles;
    irq_restore(flags);
    console_write("Tickless idles=");
    console_u64(tickless);
    console_write(" timer_interrupts=");
    console_u64(interrupts);
    console_write(" uptime_ms=");
    console_u64(frequency ? timer_ticks() / (frequency / 1000) : 0);
    console_write("\n");
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool serial_worker_ack(void *context)
{
    (void)context;
    uart_rx_interrupt(true);
    return true;
}
static void serial_status(void)
{
    if (!serial_ticket) {
        console_write("UART RX route=poll\n");
        return;
    }
    console_write("UART RX route=");
    console_write(!serial_active ? "retained" : serial_worker < 0 ? "boot" : "worker");
    console_write(" intid=");
    console_u64(serial_route.intid);
    if (serial_worker >= 0) {
        struct smp_spi_result result = smp_spi_read((unsigned)serial_worker);
        console_write(" target=");
        console_hex(serial_target);
        console_write(" received=");
        console_u64(result.received);
        console_write(" errors=");
        console_u64(result.errors);
    }
    console_write("\n");
}
static void serial_command(bool enable, const char *affinity)
{
    uint64_t flags = irq_save();
    if (!enable) {
        bool ok = serial_stop();
        if (!failed) { irq_restore(flags); }
        console_write(ok ? "UART RX uses polling.\n" : "UART RX IRQ release failed.\n");
        return;
    }
    if (!running || failed || (flags & 0x80)) {
        irq_restore(flags);
        console_write("UART RX IRQ requires irqinit and timerstart.\n");
        return;
    }
    unsigned id = 0;
    if (board && same(board, "qemu_virt")) { id = gic_virt_uart_irq((const void *)dtb, 0x200000); }
    if (board && same(board, "rpi5")) { id = gic_debug_uart_irq((const void *)dtb, 0x200000); }
    if (!id) {
        irq_restore(flags);
        console_write("UART RX IRQ route unavailable for this console. Polling is active.\n");
        return;
    }
    uint8_t target = 0;
    int worker = affinity ? smp_spi_select(affinity, &target) : -1;
    if (affinity && worker < 0) {
        irq_restore(flags);
        console_write("UART RX worker route requires a routed secondary CPU.\n");
        return;
    }
    if (serial_active && worker == serial_worker) {
        irq_restore(flags);
        serial_status();
        return;
    }
    if (!serial_stop()) {
        if (!failed) { irq_restore(flags); }
        console_write("UART RX IRQ release failed.\n");
        return;
    }
    const struct resource_range claim = {RESOURCE_IRQ, controller.description.distributor, id, 1};
    unsigned ticket = resource_acquire("uart-rx", &claim, 1);
    if (ticket) {
        enum gic_result route = worker < 0 ? gic_spi_claim(&controller, id, &serial_route)
                                           : gic_spi_claim_worker(&controller, id, target, false, &serial_route);
        if (route == GIC_OK) {
            serial_ticket = ticket;
            bool bound = worker < 0 || smp_spi_bind((unsigned)worker, id, true, serial_worker_ack, NULL);
            if (bound) {
                serial_worker = worker;
                serial_target = target;
            }
            if (bound && gic_spi_enable(&controller, &serial_route) == GIC_OK) {
                serial_active = true;
                uart_rx_interrupt_enable(true);
            } else {
                (void)serial_stop();
            }
        } else if (controller.ready) {
            (void)resource_release(ticket);
        }
    }
    if (!controller.ready) {
        failed = true;
        irq_fatal_stop();
    }
    if (!failed) { irq_restore(flags); }
    console_write(serial_active && !failed ? "UART RX IRQ buffering on.\n" : "UART RX IRQ route unavailable.\n");
    if (serial_worker >= 0) { serial_status(); }
}
bool irq_command(const char *line)
{
    const char *spi = "smpirqtest", *arg = line;
    while (*spi && *spi == *arg) {
        ++spi;
        ++arg;
    }
    if (!*spi && (!*arg || *arg == ' ')) {
        if (*arg == ' ' && (arg[1] == 'e' || arg[1] == 'l') && arg[2] == ' ' && arg[3]) {
            worker_peripheral_test(arg[1] == 'e', arg + 3);
        } else {
            console_write("Usage: smpirqtest e|l 0xAFFINITY\n");
        }
        return true;
    }
    if (same(line, "irqinit")) {
        if (irq_timer_running()) {
            console_write("Timer is running; timerstop before irqinit.\n");
        } else {
            (void)initialize();
        }
        return true;
    }
    if (same(line, "timerstart")) {
        (void)start();
        return true;
    }
    if (same(line, "timerstop")) {
        stop();
        console_write("Periodic timer stopped; CPU IRQ masked.\n");
        return true;
    }
    if (same(line, "irqinfo") || same(line, "timerinfo")) {
        info();
        return true;
    }
    if (same(line, "deadlineinfo")) {
        deadline_info();
        return true;
    }
    if (same(line, "uartirq on")) {
        serial_command(true, NULL);
        return true;
    }
    if (same(line, "uartirq off")) {
        serial_command(false, NULL);
        return true;
    }
    if (same(line, "uartirq status")) {
        serial_status();
        return true;
    }
    const char *uart = "uartirq cpu ", *affinity = line;
    while (*uart && *uart == *affinity) {
        ++uart;
        ++affinity;
    }
    if (!*uart) {
        serial_command(true, affinity);
        return true;
    }
    if (same(line, "irqtest")) {
        peripheral_test(false);
        return true;
    }
    if (same(line, "rp1irqtest")) {
        peripheral_test(true);
        return true;
    }
    if (same(line, "timertest")) {
        test();
        return true;
    }
    return false;
}
