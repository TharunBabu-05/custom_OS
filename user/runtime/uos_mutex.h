#ifndef OUROS_USER_MUTEX_H
#define OUROS_USER_MUTEX_H
#include "user.h"

/* Store in writable memory supporting atomic read-modify-write, such as
 * an EL0 heap page under the write-back user cache profile. */
struct uos_mutex {
    uint32_t word;
};
static inline int64_t uos_mutex_lock(struct uos_mutex *mutex)
{
    uint32_t unlocked = 0;
    if (__atomic_compare_exchange_n(&mutex->word, &unlocked, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return 0;
    }
    for (;;) {
        if (!__atomic_exchange_n(&mutex->word, 2, __ATOMIC_ACQUIRE)) { return 0; }
        int64_t result = uos_futex_wait(&mutex->word, 2, UOS_WAIT_MAX_MS);
        if (result && result != UOS_EAGAIN) { return result; }
    }
}
static inline int64_t uos_mutex_unlock(struct uos_mutex *mutex)
{
    uint32_t before = __atomic_exchange_n(&mutex->word, 0, __ATOMIC_RELEASE);
    if (!before) { return UOS_ERROR; }
    if (before == 2) {
        int64_t result = uos_futex_wake(&mutex->word, 1);
        if (result < 0) { return result; }
    }
    return 0;
}

/* Store in writable memory shared by threads of the same process. The
 * kernel manages ownership and transfers it to a waiter on owner death.
 * EOWNERDEAD delivers the lock with the protected data potentially incomplete. */
struct uos_pi_mutex {
    uint32_t word;
};
static inline int64_t uos_pi_mutex_lock(struct uos_pi_mutex *mutex, unsigned timeout_ms)
{ return uos_call4(UOS_SYS_FUTEX_WAIT, (uintptr_t)&mutex->word, UOS_FUTEX_PI, timeout_ms, 0); }
static inline int64_t uos_pi_mutex_unlock(struct uos_pi_mutex *mutex)
{ return uos_call2(UOS_SYS_FUTEX_WAKE, (uintptr_t)&mutex->word, UOS_FUTEX_PI); }
#endif
