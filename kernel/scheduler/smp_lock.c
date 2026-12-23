#include "cpu.h"
#include "smp_lock.h"
#ifdef OUROS_DEBUG_MEMORY
#include "console.h"

/* Each foreground CPU owns its slot. IRQ handlers never acquire these locks. */
static unsigned held[SMP_LOCK_SLOTS];
enum { LOCKDEP_DEPTH = 12 };
static struct lockdep_slot {
    unsigned depth, overflows;
    struct {
        const struct smp_lock *lock;
        enum smp_lock_class class_id;
    } stack[LOCKDEP_DEPTH];
} lockdep_slots[SMP_LOCK_SLOTS];
static uint32_t lock_edges[LOCK_CLASS_COUNT];
static unsigned lock_cycles;
static struct smp_lock lockdep_guard;
static bool acquire(struct smp_lock *, unsigned, uint64_t, uint64_t);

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

static void lockdep_enter(const struct smp_lock *lock, unsigned slot, enum smp_lock_class class_id)
{
    if (class_id == LOCK_UNCLASSIFIED) { return; }
    struct lockdep_slot *lane = &lockdep_slots[slot];
    if (lane->depth == LOCKDEP_DEPTH) {
        ++lane->overflows;
        return;
    }
    if (acquire(&lockdep_guard, slot, timer_ticks(), timer_frequency() / 100 + 1)) {
        for (unsigned i = 0; i < lane->depth; ++i) {
            unsigned parent = lane->stack[i].class_id;
            if (parent == class_id || (lock_edges[parent] & (1u << class_id))) { continue; }
            if (lockdep_reaches(class_id, parent)) { ++lock_cycles; }
            lock_edges[parent] |= 1u << class_id;
        }
        __atomic_store_n(&lockdep_guard.tickets[slot], 0, __ATOMIC_SEQ_CST);
    }
    lane->stack[lane->depth].lock = lock;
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

bool smp_lock_may_block(unsigned slot)
{
    if (!held[slot]) { return true; }
    console_write("Lock diagnostic: blocking with an IRQ-safe lock held.\n");
    return false;
}

bool smp_lock_debug_command(const char *line)
{
    if (line[0] == 'l' && line[1] == 'o' && line[2] == 'c' && line[3] == 'k') {
        const char test[] = "lockdepcheck", status[] = "lockdep";
        unsigned i = 0;
        while (line[i] && line[i] == test[i]) { ++i; }
        if (!line[i] && !test[i]) {
            unsigned before = lock_cycles;
            struct smp_lock a = {0}, b = {0};
            bool ok = lockdep_pair(&a, LOCK_TEST_A, &b, LOCK_TEST_B) &&
                lockdep_pair(&b, LOCK_TEST_B, &a, LOCK_TEST_A) && lock_cycles == before + 1;
            lock_edges[LOCK_TEST_A] = lock_edges[LOCK_TEST_B] = 0;
            lock_cycles = before;
            console_write(ok ? "PASS: lock dependency cycle detected.\n" : "FAIL: lock dependency cycle.\n");
            return true;
        }
        i = 0;
        while (line[i] && line[i] == status[i]) { ++i; }
        if (!line[i] && !status[i]) {
            console_write("Lock dependency cycles=");
            console_u64(lock_cycles);
            unsigned overflows = 0;
            for (unsigned cpu = 0; cpu < SMP_LOCK_SLOTS; ++cpu) { overflows += lockdep_slots[cpu].overflows; }
            console_write(" overflows=");
            console_u64(overflows);
            console_write("\n");
            return true;
        }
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
    bool sleeping = acquired && !smp_lock_may_block(SMP_LOCK_BOOT);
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
        for (;;) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(word, &expected, slot + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return true;
            }
            if (timer_ticks() - start >= budget) { return false; }
            __asm__ volatile("yield");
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

    for (unsigned peer = 0; peer < SMP_LOCK_SLOTS; ++peer) {
        if (peer == slot) { continue; }
        for (;;) {
            uint32_t other = ticket(lock, peer);
            if (other != CHOOSING && (!other || other > mine || (other == mine && peer > slot))) { break; }
            if (timer_ticks() - start >= budget) { goto withdraw; }
            __asm__ volatile("yield");
        }
    }
    if (timer_ticks() - start < budget) { return true; }

withdraw:
    set_ticket(lock, slot, 0);
    return false;
}

bool smp_lock_acquire(struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget)
{
    bool acquired = acquire(lock, slot, start, budget);
#ifdef OUROS_DEBUG_MEMORY
    if (acquired) { ++held[slot]; }
#endif
    return acquired;
}

#ifdef OUROS_DEBUG_MEMORY
bool smp_lock_acquire_class(
    struct smp_lock *lock, unsigned slot, uint64_t start, uint64_t budget, enum smp_lock_class class_id)
{
    if (!smp_lock_acquire(lock, slot, start, budget)) { return false; }
    lockdep_enter(lock, slot, class_id);
    return true;
}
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
