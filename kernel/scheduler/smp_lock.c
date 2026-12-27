#include "cpu.h"
#include "smp_lock.h"
#include "flight.h"
#ifdef OUROS_DEBUG_MEMORY
#include "console.h"
#include "mmu.h"

/* Lock validator (kernel plan task 527), -DebugMemory builds only.
 *
 * Every lock has a class: the explicit class its users name, or else a
 * class of its own, allocated the first time the lock is taken. The first
 * order seen between two classes is recorded with the call site that
 * created it. A later acquisition in the reverse order, a sleep while a
 * lock is held, and a lock taken inside an IRQ handler (where no lock is
 * IRQ-safe today) each print a LOCKDEP line with both call sites. */
static unsigned held[SMP_LOCK_SLOTS], in_irq[SMP_LOCK_SLOTS];
enum { LOCKDEP_DEPTH = 12, LOCKDEP_CLASSES = 32 };
_Static_assert((unsigned)LOCK_CLASS_COUNT <= (unsigned)LOCKDEP_CLASSES, "static lock classes fit the dependency graph");
static struct lockdep_slot {
    unsigned depth, overflows;
    struct {
        const struct smp_lock *lock;
        unsigned class_id;
        uintptr_t site;
    } stack[LOCKDEP_DEPTH];
} lockdep_slots[SMP_LOCK_SLOTS];
static uint32_t lock_edges[LOCKDEP_CLASSES];
static uintptr_t edge_sites[LOCKDEP_CLASSES][LOCKDEP_CLASSES];
static const struct smp_lock *dynamic_locks[LOCKDEP_CLASSES];
static unsigned dynamic_classes = LOCK_CLASS_COUNT, unclassified, lock_cycles, sleep_reports, irq_reports;
static struct smp_lock lockdep_guard;
static bool acquire(struct smp_lock *, unsigned, uint64_t, uint64_t);
static const char *const class_names[LOCK_CLASS_COUNT] = {"unclassified",     "VFS cursor",  "VFS namespace",
                                                          "socket queue",     "kernel heap", "page allocator",
                                                          "descriptor table", "test A",      "test B"};

static bool lockdep_lock(unsigned slot)
{ return acquire(&lockdep_guard, slot, timer_ticks(), timer_frequency() / 100 + 1); }

static void lockdep_unlock(unsigned slot) { __atomic_store_n(&lockdep_guard.tickets[slot], 0, __ATOMIC_SEQ_CST); }

static void class_name(unsigned class_id)
{
    if (class_id < LOCK_CLASS_COUNT) {
        console_write(class_names[class_id]);
    } else {
        console_write("lock@");
        console_hex((uintptr_t)dynamic_locks[class_id]);
    }
}

static void site(const char *label, uintptr_t pc)
{
    console_write(label);
    console_hex(pc);
}

/* Called with the guard held. Returns LOCK_UNCLASSIFIED when the dynamic
 * classes are used up; that lock is then not checked. */
static unsigned dynamic_class(const struct smp_lock *lock)
{
    for (unsigned i = LOCK_CLASS_COUNT; i < dynamic_classes; ++i) {
        if (dynamic_locks[i] == lock) { return i; }
    }
    if (dynamic_classes == LOCKDEP_CLASSES) {
        ++unclassified;
        return LOCK_UNCLASSIFIED;
    }
    dynamic_locks[dynamic_classes] = lock;
    return dynamic_classes++;
}

static bool lockdep_reaches(unsigned from, unsigned target)
{
    uint32_t seen = 0, pending = 1u << from;
    while (pending) {
        unsigned node = (unsigned)__builtin_ctz(pending);
        if (node == target) { return true; }
        seen |= 1u << node;
        pending = (pending | lock_edges[node]) & ~seen;
    }
    return false;
}

/* The first edge leaving from on a path to target, for the report. */
static unsigned first_hop(unsigned from, unsigned target)
{
    for (uint32_t next = lock_edges[from]; next; next &= next - 1) {
        unsigned hop = (unsigned)__builtin_ctz(next);
        if (hop == target || lockdep_reaches(hop, target)) { return hop; }
    }
    return target;
}

static void lockdep_enter(const struct smp_lock *lock, unsigned slot, unsigned class_id, uintptr_t pc)
{
    struct lockdep_slot *lane = &lockdep_slots[slot];
    if (lane->depth == LOCKDEP_DEPTH) {
        ++lane->overflows;
        return;
    }
    if (lockdep_lock(slot)) {
        if (class_id == LOCK_UNCLASSIFIED) { class_id = dynamic_class(lock); }
        if (class_id != LOCK_UNCLASSIFIED && in_irq[slot]) {
            ++irq_reports;
            console_write("LOCKDEP: ");
            class_name(class_id);
            site(" taken in an IRQ handler at ", pc);
            console_write("\n");
        }
        for (unsigned i = 0; class_id != LOCK_UNCLASSIFIED && i < lane->depth; ++i) {
            unsigned parent = lane->stack[i].class_id;
            if (parent == LOCK_UNCLASSIFIED || parent == class_id || (lock_edges[parent] & (1u << class_id))) {
                continue;
            }
            if (lockdep_reaches(class_id, parent)) {
                ++lock_cycles;
                unsigned hop = first_hop(class_id, parent);
                console_write("LOCKDEP: order inversion: ");
                class_name(class_id);
                site(" taken at ", pc);
                console_write(" while holding ");
                class_name(parent);
                site(" (taken at ", lane->stack[i].site);
                console_write("); the first order ");
                class_name(class_id);
                console_write(" -> ");
                class_name(hop);
                site(" was set at ", edge_sites[class_id][hop]);
                console_write("\n");
            }
            lock_edges[parent] |= 1u << class_id;
            edge_sites[parent][class_id] = pc;
        }
        lockdep_unlock(slot);
    }
    lane->stack[lane->depth].lock = lock;
    lane->stack[lane->depth].site = pc;
    lane->stack[lane->depth++].class_id = class_id;
}

static void lockdep_leave(const struct smp_lock *lock, unsigned slot)
{
    struct lockdep_slot *lane = &lockdep_slots[slot];
    for (unsigned n = lane->depth; n > 0; --n) {
        if (lane->stack[n - 1].lock != lock) { continue; }
        --lane->depth;
        for (unsigned i = n - 1; i < lane->depth; ++i) { lane->stack[i] = lane->stack[i + 1]; }
        return;
    }
}

void smp_lock_irq_enter(unsigned slot)
{
    if (slot < SMP_LOCK_SLOTS) { ++in_irq[slot]; }
}

void smp_lock_irq_exit(unsigned slot)
{
    if (slot < SMP_LOCK_SLOTS && in_irq[slot]) { --in_irq[slot]; }
}

static void forget_test_classes(void)
{
    lock_edges[LOCK_TEST_A] = lock_edges[LOCK_TEST_B] = 0;
    for (unsigned i = 0; i < LOCKDEP_CLASSES; ++i) { lock_edges[i] &= ~((1u << LOCK_TEST_A) | (1u << LOCK_TEST_B)); }
}

static bool lockdep_pair(struct smp_lock *first, enum smp_lock_class a, struct smp_lock *second, enum smp_lock_class b)
{
    unsigned slot = smp_current_slot();
    uint64_t budget = timer_frequency() / 10 + 1;
    if (!smp_lock_acquire_class(first, slot, timer_ticks(), budget, a)) { return false; }
    bool ok = smp_lock_acquire_class(second, slot, timer_ticks(), budget, b);
    if (ok) { smp_lock_release(second, slot); }
    smp_lock_release(first, slot);
    return ok;
}

static const char *const io_lock_names[] = {"none", "VFS cursor", "VFS namespace", "socket queue"};

static void io_lock_report(const char *failure, enum io_lock_rank current, enum io_lock_rank requested)
{
    console_write("Lock diagnostic: ");
    console_write(failure);
    console_write(" held=");
    console_write(io_lock_names[current]);
    console_write(" requested=");
    console_write(io_lock_names[requested]);
    console_write("\n");
}

static bool may_block(unsigned slot, uintptr_t pc)
{
    if (!held[slot]) { return true; }
    ++sleep_reports;
    console_write("Lock diagnostic: blocking with an IRQ-safe lock held.");
    const struct lockdep_slot *lane = &lockdep_slots[slot];
    if (lane->depth) {
        console_write(" LOCKDEP: sleep at ");
        console_hex(pc);
        console_write(" while holding ");
        class_name(lane->stack[lane->depth - 1].class_id);
        site(" taken at ", lane->stack[lane->depth - 1].site);
    }
    console_write("\n");
    return false;
}

bool smp_lock_may_block(unsigned slot) { return may_block(slot, (uintptr_t)__builtin_return_address(0)); }

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool smp_lock_debug_command(const char *line)
{
    if (same(line, "lockdepcheck")) {
        unsigned before = lock_cycles;
        struct smp_lock a = {0}, b = {0};
        bool ok = lockdep_pair(&a, LOCK_TEST_A, &b, LOCK_TEST_B) && lockdep_pair(&b, LOCK_TEST_B, &a, LOCK_TEST_A) &&
            lock_cycles == before + 1;
        forget_test_classes();
        lock_cycles = before;
        console_write(ok ? "PASS: lock dependency cycle detected.\n" : "FAIL: lock dependency cycle.\n");
        return true;
    }
    if (same(line, "lockdepcheck sleep") || same(line, "lockdepcheck irq")) {
        bool sleeping = line[13] == 's';
        unsigned slot = smp_current_slot(), before = sleeping ? sleep_reports : irq_reports;
        struct smp_lock a = {0};
        if (!sleeping) { smp_lock_irq_enter(slot); }
        bool ok = smp_lock_acquire_class(&a, slot, timer_ticks(), timer_frequency() / 10 + 1, LOCK_TEST_A);
        if (!sleeping) { smp_lock_irq_exit(slot); }
        if (ok && sleeping) { ok = !may_block(slot, (uintptr_t)__builtin_return_address(0)); }
        if (ok) { smp_lock_release(&a, slot); }
        ok = ok && (sleeping ? sleep_reports : irq_reports) == before + 1 && smp_lock_may_block(slot);
        if (sleeping) {
            sleep_reports = before;
        } else {
            irq_reports = before;
        }
        console_write(
            ok ? (sleeping ? "PASS: sleep with a lock held reported.\n" : "PASS: lock in an IRQ handler reported.\n")
               : "FAIL: lock context check.\n");
        return true;
    }
    if (same(line, "lockdep")) {
        console_write("Lock dependency cycles=");
        console_u64(lock_cycles);
        unsigned overflows = 0;
        for (unsigned cpu = 0; cpu < SMP_LOCK_SLOTS; ++cpu) { overflows += lockdep_slots[cpu].overflows; }
        console_write(" overflows=");
        console_u64(overflows);
        console_write(" sleeps=");
        console_u64(sleep_reports);
        console_write(" irq=");
        console_u64(irq_reports);
        console_write(" classes=");
        console_u64(dynamic_classes);
        console_write(" unchecked=");
        console_u64(unclassified);
        console_write("\n");
        return true;
    }
    const char command[] = "iolockcheck";
    for (unsigned i = 0; i < sizeof(command); ++i) {
        if (line[i] != command[i]) { return false; }
    }
    enum io_lock_rank previous, unused;
    struct smp_lock socket = {0}, cursor = {0};
    bool acquired = smp_io_lock_acquire(&socket, IO_SOCKET, &previous);
    bool inversion = acquired && !smp_io_lock_acquire(&cursor, IO_CURSOR, &unused);
    if (acquired && !inversion) { smp_io_lock_release(&cursor, IO_CURSOR, unused); }
    unsigned reports = sleep_reports;
    bool sleeping = acquired && !smp_lock_may_block(SMP_LOCK_BOOT);
    sleep_reports = reports;
    if (acquired) { smp_io_lock_release(&socket, IO_SOCKET, previous); }
    console_write(
        inversion && sleeping && smp_lock_may_block(SMP_LOCK_BOOT) && smp_lock_idle(&socket)
            ? "PASS: I/O lock inversion and blocking context diagnosed.\n"
            : "FAIL: I/O lock diagnostics.\n");
    return true;
}
#endif

/* One foreground writer per CPU. IRQ handlers never take these locks. */
static enum io_lock_rank current_io_rank[SMP_LOCK_SLOTS];

bool smp_io_lock_acquire(struct smp_lock *lock, enum io_lock_rank rank, enum io_lock_rank *previous)
{
    unsigned slot = smp_current_slot();
    if (!io_lock_enter(&current_io_rank[slot], rank, previous)) {
#ifdef OUROS_DEBUG_MEMORY
        io_lock_report("I/O inversion", current_io_rank[slot], rank);
#endif
        return false;
    }
    if (smp_lock_acquire_class(
            lock, slot, timer_ticks(), timer_frequency() / 1000 + 1,
            (enum smp_lock_class)(LOCK_CURSOR + rank - IO_CURSOR))) {
        return true;
    }
    (void)io_lock_leave(&current_io_rank[slot], rank, *previous);
    return false;
}

void smp_io_lock_release(struct smp_lock *lock, enum io_lock_rank rank, enum io_lock_rank previous)
{
    unsigned slot = smp_current_slot();
    if (!io_lock_leave(&current_io_rank[slot], rank, previous)) {
#ifdef OUROS_DEBUG_MEMORY
        io_lock_report("I/O release order", current_io_rank[slot], rank);
#endif
        return;
    }
    smp_lock_release(lock, slot);
}

#define CHOOSING UINT32_MAX

static uint32_t ticket(const struct smp_lock *lock, unsigned slot)
{ return __atomic_load_n(&lock->tickets[slot], __ATOMIC_SEQ_CST); }

static void set_ticket(struct smp_lock *lock, unsigned slot, uint32_t value)
{ __atomic_store_n(&lock->tickets[slot], value, __ATOMIC_SEQ_CST); }

static uint32_t *atomic_word(const struct smp_lock *lock) { return __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE); }

bool smp_lock_bind_atomic(struct smp_lock *lock, uint32_t *word)
{
    if (!word || ((uintptr_t)word & 3) || atomic_word(lock) || !smp_lock_idle(lock)) { return false; }
#ifdef OUROS_DEBUG_MEMORY
    /* ADR 0002: BCM2712 aborts exclusive accesses to Normal-NC memory. */
    if (mmu_enabled() && !mmu_writeback_buffer((uintptr_t)word, sizeof(*word))) {
        console_write("LOCKDEP: refusing a lock word outside cacheable memory at ");
        console_hex((uintptr_t)word);
        console_write("\n");
        return false;
    }
#endif
    __atomic_store_n(word, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&lock->word, word, __ATOMIC_RELEASE);
    return true;
}

bool smp_lock_atomic(const struct smp_lock *lock) { return atomic_word(lock) != 0; }

static bool acquire(struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget)
{
    if (slot >= SMP_LOCK_SLOTS || ticket(lock, slot) || timer_ticks() - start >= budget) { return false; }
    uint32_t *word = atomic_word(lock);
    if (word) {
        /* Owner identity is slot+1. A slot never re-enters its own lock. */
        if (__atomic_load_n(word, __ATOMIC_RELAXED) == slot + 1) { return false; }
        uint64_t contended = 0;
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(word, &expected, slot + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                /* Only contended acquisitions are traced (task 560). */
#if !__STDC_HOSTED__ /* host tests link no flight recorder */
                if (contended && flight_active()) {
                    uint64_t now = timer_ticks();
                    flight_record(FLIGHT_LOCK, contended, (uintptr_t)lock, slot, now - contended);
                }
#endif
                return true;
            }
            if (!contended) { contended = timer_ticks(); }
            if (timer_ticks() - start >= budget) { return false; }
            arch_cpu_relax();
        }
    }

    /* The doorway and ticket share one atomic word. The boot CPU and
     * each worker write only their own word. */
    set_ticket(lock, slot, CHOOSING);
    uint32_t highest = 0;
    for (unsigned peer = 0; peer < SMP_LOCK_SLOTS; ++peer) {
        uint32_t other = ticket(lock, peer);
        if (other != CHOOSING && other > highest) { highest = other; }
    }
    if (highest == CHOOSING - 1) { goto withdraw; }
    uint32_t mine = highest + 1;
    set_ticket(lock, slot, mine);

    uint64_t waited = 0;
    for (unsigned peer = 0; peer < SMP_LOCK_SLOTS; ++peer) {
        if (peer == slot) { continue; }
        for (;;) {
            uint32_t other = ticket(lock, peer);
            if (other != CHOOSING && (!other || other > mine || (other == mine && peer > slot))) { break; }
            if (!waited) { waited = timer_ticks(); }
            if (timer_ticks() - start >= budget) { goto withdraw; }
            arch_cpu_relax();
        }
    }
    if (timer_ticks() - start < budget) {
        /* Contended ticket acquisitions are traced like atomic ones (task 617). */
#if !__STDC_HOSTED__
        if (waited && flight_active()) {
            flight_record(FLIGHT_LOCK, waited, (uintptr_t)lock, slot, timer_ticks() - waited);
        }
#endif
        return true;
    }

withdraw:
    set_ticket(lock, slot, 0);
    return false;
}

#ifdef OUROS_DEBUG_MEMORY
static bool
acquire_tracked(struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget, unsigned class_id, uintptr_t pc)
{
    if (!acquire(lock, slot, start, budget)) { return false; }
    ++held[slot];
    lockdep_enter(lock, slot, class_id, pc);
    return true;
}

bool smp_lock_acquire(struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget)
{ return acquire_tracked(lock, slot, start, budget, LOCK_UNCLASSIFIED, (uintptr_t)__builtin_return_address(0)); }

bool smp_lock_acquire_class(
    struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget, enum smp_lock_class class_id)
{ return acquire_tracked(lock, slot, start, budget, class_id, (uintptr_t)__builtin_return_address(0)); }
#else
bool smp_lock_acquire(struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget)
{ return acquire(lock, slot, start, budget); }
#endif

void smp_lock_release(struct smp_lock *lock, unsigned slot)
{
    uint32_t *word = atomic_word(lock);
    if (slot >= SMP_LOCK_SLOTS) { return; }
    if (!word) {
        if (!ticket(lock, slot)) { return; }
        set_ticket(lock, slot, 0);
    } else {
        /* Only the owner clears the word; a stray release leaves it held. */
        uint32_t owner = slot + 1;
        if (!__atomic_compare_exchange_n(word, &owner, 0, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { return; }
    }
#ifdef OUROS_DEBUG_MEMORY
    lockdep_leave(lock, slot);
    --held[slot];
#endif
}

bool smp_lock_idle(const struct smp_lock *lock)
{
    uint32_t *word = atomic_word(lock);
    if (word && __atomic_load_n(word, __ATOMIC_ACQUIRE)) { return false; }
    for (unsigned slot = 0; slot < SMP_LOCK_SLOTS; ++slot) {
        if (ticket(lock, slot)) { return false; }
    }
    return true;
}
