#include "cpu.h"
#include "smp_lock.h"
#ifdef OUROS_DEBUG_MEMORY
#include "console.h"
#include "io_lock_order.h"

/* Each foreground CPU owns its slot. IRQ handlers never acquire these locks. */
static unsigned held[SMP_LOCK_SLOTS];

bool smp_lock_may_block(unsigned slot)
{
    if (!held[slot]) { return true; }
    console_write("Lock diagnostic: blocking with an IRQ-safe lock held.\n");
    return false;
}

bool smp_lock_debug_command(const char *line)
{
    const char command[]="iolockcheck";
    for (unsigned i=0;i<sizeof(command);++i) { if (line[i]!=command[i]) { return false; } }
    enum io_lock_rank current=IO_UNLOCKED,previous=IO_UNLOCKED,unused;
    bool raised=io_lock_enter(&current,IO_NAMESPACE,&previous);
    bool inversion=raised && !io_lock_enter(&current,IO_CURSOR,&unused);
    struct smp_lock lock={0};
    bool acquired=smp_lock_acquire(&lock,SMP_LOCK_BOOT,timer_ticks(),timer_frequency());
    bool sleeping=acquired && !smp_lock_may_block(SMP_LOCK_BOOT);
    if (acquired) { smp_lock_release(&lock,SMP_LOCK_BOOT); }
    console_write(inversion && sleeping && smp_lock_may_block(SMP_LOCK_BOOT) && smp_lock_idle(&lock) ?
        "PASS: I/O lock inversion and blocking context diagnosed.\n" : "FAIL: I/O lock diagnostics.\n");
    return true;
}
#endif

#define CHOOSING UINT32_MAX

static uint32_t ticket(const struct smp_lock *lock,unsigned slot)
{ return __atomic_load_n(&lock->tickets[slot],__ATOMIC_SEQ_CST); }

static void set_ticket(struct smp_lock *lock,unsigned slot,uint32_t value)
{ __atomic_store_n(&lock->tickets[slot],value,__ATOMIC_SEQ_CST); }

static uint32_t *atomic_word(const struct smp_lock *lock)
{ return __atomic_load_n(&lock->word,__ATOMIC_ACQUIRE); }

bool smp_lock_bind_atomic(struct smp_lock *lock,uint32_t *word)
{
    if (!word || ((uintptr_t)word&3) || atomic_word(lock) || !smp_lock_idle(lock)) { return false; }
    __atomic_store_n(word,0,__ATOMIC_RELAXED);
    __atomic_store_n(&lock->word,word,__ATOMIC_RELEASE);
    return true;
}

bool smp_lock_atomic(const struct smp_lock *lock) { return atomic_word(lock)!=0; }

static bool acquire(struct smp_lock *lock,unsigned slot,uint64_t start,uint64_t budget)
{
    if (slot>=SMP_LOCK_SLOTS || ticket(lock,slot) || timer_ticks()-start>=budget) { return false; }
    uint32_t *word=atomic_word(lock);
    if (word) {
        /* Owner identity is slot+1. A slot never re-enters its own lock. */
        if (__atomic_load_n(word,__ATOMIC_RELAXED)==slot+1) { return false; }
        for (;;) {
            uint32_t expected=0;
            if (__atomic_compare_exchange_n(word,&expected,slot+1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) { return true; }
            if (timer_ticks()-start>=budget) { return false; }
            __asm__ volatile("yield");
        }
    }

    /* The doorway and ticket share one atomic word. The boot CPU and
     * each worker write only their own word. */
    set_ticket(lock,slot,CHOOSING);
    uint32_t highest=0;
    for (unsigned peer=0;peer<SMP_LOCK_SLOTS;++peer) {
        uint32_t other=ticket(lock,peer);
        if (other!=CHOOSING && other>highest) { highest=other; }
    }
    if (highest==CHOOSING-1) { goto withdraw; }
    uint32_t mine=highest+1;
    set_ticket(lock,slot,mine);

    for (unsigned peer=0;peer<SMP_LOCK_SLOTS;++peer) {
        if (peer==slot) { continue; }
        for (;;) {
            uint32_t other=ticket(lock,peer);
            if (other!=CHOOSING && (!other || other>mine || (other==mine && peer>slot))) { break; }
            if (timer_ticks()-start>=budget) { goto withdraw; }
            __asm__ volatile("yield");
        }
    }
    if (timer_ticks()-start<budget) { return true; }

withdraw:
    set_ticket(lock,slot,0);
    return false;
}

bool smp_lock_acquire(struct smp_lock *lock,unsigned slot,uint64_t start,uint64_t budget)
{
    bool acquired=acquire(lock,slot,start,budget);
#ifdef OUROS_DEBUG_MEMORY
    if (acquired) { ++held[slot]; }
#endif
    return acquired;
}

void smp_lock_release(struct smp_lock *lock,unsigned slot)
{
    uint32_t *word=atomic_word(lock);
    if (slot>=SMP_LOCK_SLOTS) { return; }
    if (!word) {
        if (!ticket(lock,slot)) { return; }
        set_ticket(lock,slot,0);
    } else {
    /* Only the owner clears the word; a stray release leaves it held. */
        uint32_t owner=slot+1;
        if (!__atomic_compare_exchange_n(word,&owner,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) { return; }
    }
#ifdef OUROS_DEBUG_MEMORY
    --held[slot];
#endif
}

bool smp_lock_idle(const struct smp_lock *lock)
{
    uint32_t *word=atomic_word(lock);
    if (word && __atomic_load_n(word,__ATOMIC_ACQUIRE)) { return false; }
    for (unsigned slot=0;slot<SMP_LOCK_SLOTS;++slot) {
        if (ticket(lock,slot)) { return false; }
    }
    return true;
}
