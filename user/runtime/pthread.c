#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include "libc.h"

static int thread_error(int64_t error)
{
    switch (error) {
        case 0: return 0;
        case UOS_EAGAIN:
        case UOS_ENOSPC: return EAGAIN;
        case UOS_ECHILD: return ESRCH;
        case UOS_EINTR: return EINTR;
        case UOS_ENOMEM: return ENOMEM;
        case UOS_EDEADLK: return EDEADLK;
        case UOS_EACCES: return EPERM;
        case UOS_ETIMEDOUT: return ETIMEDOUT;
        default: return EINVAL;
    }
}

pthread_t pthread_self(void) { return (pthread_t)uos_gettid(); }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

/* ---- attributes (task 575) ---- */
int pthread_attr_init(pthread_attr_t *a)
{
    *a = (pthread_attr_t){PTHREAD_CREATE_JOINABLE, UOS_THREAD_STACK_PAGES * 4096};
    return 0;
}
int pthread_attr_destroy(pthread_attr_t *a)
{
    (void)a;
    return 0;
}
int pthread_attr_setdetachstate(pthread_attr_t *a, int state)
{
    if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED) { return EINVAL; }
    a->detachstate = state;
    return 0;
}
int pthread_attr_getdetachstate(const pthread_attr_t *a, int *state)
{
    *state = a->detachstate;
    return 0;
}
int pthread_attr_setstacksize(pthread_attr_t *a, size_t bytes)
{
    if (bytes < PTHREAD_STACK_MIN || bytes > UOS_THREAD_STACK_PAGES * 4096) { return EINVAL; }
    a->stacksize = bytes;
    return 0;
}
int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *bytes)
{
    *bytes = a->stacksize ? a->stacksize : UOS_THREAD_STACK_PAGES * 4096;
    return 0;
}
int pthread_mutexattr_init(pthread_mutexattr_t *a)
{
    *a = (pthread_mutexattr_t){PTHREAD_MUTEX_DEFAULT, PTHREAD_PROCESS_PRIVATE, PTHREAD_MUTEX_STALLED};
    return 0;
}
int pthread_mutexattr_setpshared(pthread_mutexattr_t *a, int shared)
{
    if (shared != PTHREAD_PROCESS_PRIVATE && shared != PTHREAD_PROCESS_SHARED) { return EINVAL; }
    a->pshared = shared;
    return 0;
}
int pthread_mutexattr_getpshared(const pthread_mutexattr_t *a, int *shared)
{
    *shared = a->pshared;
    return 0;
}
int pthread_mutexattr_setrobust(pthread_mutexattr_t *a, int robust)
{
    if (robust != PTHREAD_MUTEX_STALLED && robust != PTHREAD_MUTEX_ROBUST) { return EINVAL; }
    a->robust = robust;
    return 0;
}
int pthread_mutexattr_getrobust(const pthread_mutexattr_t *a, int *robust)
{
    *robust = a->robust;
    return 0;
}
int pthread_mutexattr_destroy(pthread_mutexattr_t *a)
{
    (void)a;
    return 0;
}
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type)
{
    if (type != PTHREAD_MUTEX_NORMAL && type != PTHREAD_MUTEX_ERRORCHECK && type != PTHREAD_MUTEX_RECURSIVE) {
        return EINVAL;
    }
    a->type = type;
    return 0;
}
int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type)
{
    *type = a->type;
    return 0;
}
int pthread_condattr_init(pthread_condattr_t *a)
{
    *a = (pthread_condattr_t){CLOCK_REALTIME, PTHREAD_PROCESS_PRIVATE};
    return 0;
}
/* Condition variables wait on a futex word, which the kernel keys by the
 * shared object when the memory is shared: both kinds work everywhere. */
int pthread_condattr_setpshared(pthread_condattr_t *a, int shared)
{
    if (shared != PTHREAD_PROCESS_PRIVATE && shared != PTHREAD_PROCESS_SHARED) { return EINVAL; }
    a->pshared = shared;
    return 0;
}
int pthread_condattr_getpshared(const pthread_condattr_t *a, int *shared)
{
    *shared = a->pshared;
    return 0;
}
int pthread_condattr_destroy(pthread_condattr_t *a)
{
    (void)a;
    return 0;
}
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock)
{
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) { return EINVAL; }
    a->clock = clock;
    return 0;
}
int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock)
{
    *clock = a->clock;
    return 0;
}

/* ---- mutexes ---- */
enum { MUTEX_ROBUST = 1, MUTEX_INCONSISTENT = 2, MUTEX_UNRECOVERABLE = 4 };
int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes)
{
    *mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    if (attributes) {
        mutex->type = attributes->type;
        if (attributes->robust == PTHREAD_MUTEX_ROBUST) { mutex->flags = MUTEX_ROBUST; }
    }
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    if (mutex->flags & MUTEX_ROBUST) { return __atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) ? EBUSY : 0; }
    return __atomic_load_n(&mutex->lock.word, __ATOMIC_RELAXED) ? EBUSY : 0;
}

/* Robust mutexes (task 578) are kernel PI mutexes: the kernel tracks the
 * owner across processes and reports its death as EOWNERDEAD. */
static int robust_lock(pthread_mutex_t *mutex, bool wait)
{
    pthread_t self = pthread_self();
    if (__atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) == self) {
        if (mutex->type != PTHREAD_MUTEX_RECURSIVE) { return wait ? EDEADLK : EBUSY; }
        if (mutex->count == UINT32_MAX) { return EAGAIN; }
        ++mutex->count;
        return 0;
    }
    if (__atomic_load_n(&mutex->flags, __ATOMIC_ACQUIRE) & MUTEX_UNRECOVERABLE) { return ENOTRECOVERABLE; }
    int64_t status;
    do {
        status = uos_pi_mutex_lock((struct uos_pi_mutex *)&mutex->lock, wait ? UOS_WAIT_MAX_MS : 0);
    } while (wait && (status == UOS_ETIMEDOUT || status == UOS_EINTR));
    if (status == UOS_ETIMEDOUT) { return EBUSY; }
    if (status && status != UOS_EOWNERDEAD) { return thread_error(status); }
    if (__atomic_load_n(&mutex->flags, __ATOMIC_ACQUIRE) & MUTEX_UNRECOVERABLE) {
        (void)uos_pi_mutex_unlock((struct uos_pi_mutex *)&mutex->lock);
        return ENOTRECOVERABLE;
    }
    __atomic_store_n(&mutex->owner, self, __ATOMIC_RELAXED);
    mutex->count = 1;
    if (status == UOS_EOWNERDEAD) {
        __atomic_or_fetch(&mutex->flags, MUTEX_INCONSISTENT, __ATOMIC_RELEASE);
        return EOWNERDEAD;
    }
    return 0;
}
static int robust_unlock(pthread_mutex_t *mutex)
{
    if (__atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) != pthread_self()) { return EPERM; }
    if (--mutex->count) { return 0; }
    if (mutex->flags & MUTEX_INCONSISTENT) {
        __atomic_store_n(&mutex->flags, (mutex->flags & ~MUTEX_INCONSISTENT) | MUTEX_UNRECOVERABLE, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&mutex->owner, 0, __ATOMIC_RELAXED);
    return thread_error(uos_pi_mutex_unlock((struct uos_pi_mutex *)&mutex->lock));
}
int pthread_mutex_consistent(pthread_mutex_t *mutex)
{
    if (!(mutex->flags & MUTEX_INCONSISTENT) || __atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) != pthread_self()) {
        return EINVAL;
    }
    __atomic_and_fetch(&mutex->flags, ~(unsigned)MUTEX_INCONSISTENT, __ATOMIC_RELEASE);
    return 0;
}
int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    if (mutex->flags & MUTEX_ROBUST) { return robust_lock(mutex, true); }
    pthread_t self = mutex->type ? pthread_self() : 0;
    if (mutex->type && __atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) == self) {
        if (mutex->type == PTHREAD_MUTEX_ERRORCHECK) { return EDEADLK; }
        if (mutex->count == UINT32_MAX) { return EAGAIN; }
        ++mutex->count;
        return 0;
    }
    int64_t status;
    do {
        status = uos_mutex_lock(&mutex->lock);
    } while (status == UOS_ETIMEDOUT || status == UOS_EINTR);
    if (!status && mutex->type) {
        __atomic_store_n(&mutex->owner, self, __ATOMIC_RELAXED);
        mutex->count = 1;
    }
    return thread_error(status);
}
int pthread_mutex_trylock(pthread_mutex_t *mutex)
{
    if (mutex->flags & MUTEX_ROBUST) { return robust_lock(mutex, false); }
    pthread_t self = mutex->type ? pthread_self() : 0;
    if (mutex->type == PTHREAD_MUTEX_RECURSIVE && __atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) == self) {
        ++mutex->count;
        return 0;
    }
    uint32_t unlocked = 0;
    if (!__atomic_compare_exchange_n(&mutex->lock.word, &unlocked, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return EBUSY;
    }
    if (mutex->type) {
        __atomic_store_n(&mutex->owner, self, __ATOMIC_RELAXED);
        mutex->count = 1;
    }
    return 0;
}
int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    if (mutex->flags & MUTEX_ROBUST) { return robust_unlock(mutex); }
    if (mutex->type) {
        if (__atomic_load_n(&mutex->owner, __ATOMIC_RELAXED) != pthread_self()) { return EPERM; }
        if (--mutex->count) { return 0; }
        __atomic_store_n(&mutex->owner, 0, __ATOMIC_RELAXED);
    }
    return thread_error(uos_mutex_unlock(&mutex->lock));
}

/* ---- per-thread records: keys, cleanup and cancellation ---- */
struct thread_record {
    struct thread_record *next;
    pthread_t id, creator;
    void *(*entry)(void *);
    void *argument, *value;
    bool finished, detached, cancel_pending, cancel_disabled, exiting;
    struct __pthread_cleanup *cleanup;
    const void *values[PTHREAD_KEYS_MAX];
    jmp_buf exit;
};
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static struct thread_record *threads, main_record;
static void (*destructors[PTHREAD_KEYS_MAX])(void *);
static bool keys_used[PTHREAD_KEYS_MAX];

/* The calling thread's record: the main thread's when it is not a
 * pthread. Records stay put while their thread runs. */
static struct thread_record *current(void)
{
    pthread_t self = pthread_self();
    struct thread_record *found = &main_record;
    (void)pthread_mutex_lock(&threads_lock);
    for (struct thread_record *t = threads; t; t = t->next) {
        if (t->id == self) {
            found = t;
            break;
        }
    }
    (void)pthread_mutex_unlock(&threads_lock);
    return found;
}

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *))
{
    int error = pthread_mutex_lock(&threads_lock);
    if (error) { return error; }
    unsigned k = 0;
    while (k < PTHREAD_KEYS_MAX && keys_used[k]) { ++k; }
    if (k < PTHREAD_KEYS_MAX) {
        keys_used[k] = true;
        destructors[k] = destructor;
        main_record.values[k] = NULL;
        for (struct thread_record *t = threads; t; t = t->next) { t->values[k] = NULL; }
        *key = k;
    }
    (void)pthread_mutex_unlock(&threads_lock);
    return k < PTHREAD_KEYS_MAX ? 0 : EAGAIN;
}
int pthread_key_delete(pthread_key_t key)
{
    if (key >= PTHREAD_KEYS_MAX || !keys_used[key]) { return EINVAL; }
    keys_used[key] = false;
    destructors[key] = NULL;
    return 0;
}
void *pthread_getspecific(pthread_key_t key)
{ return key < PTHREAD_KEYS_MAX && keys_used[key] ? (void *)(uintptr_t)current()->values[key] : NULL; }
int pthread_setspecific(pthread_key_t key, const void *value)
{
    if (key >= PTHREAD_KEYS_MAX || !keys_used[key]) { return EINVAL; }
    current()->values[key] = value;
    return 0;
}
#if defined(__aarch64__)
static void run_destructors(struct thread_record *t)
{
    for (unsigned round = 0; round < PTHREAD_DESTRUCTOR_ITERATIONS; ++round) {
        bool again = false;
        for (unsigned k = 0; k < PTHREAD_KEYS_MAX; ++k) {
            void *value = (void *)(uintptr_t)t->values[k];
            if (!value || !keys_used[k] || !destructors[k]) { continue; }
            t->values[k] = NULL;
            destructors[k](value);
            again = true;
        }
        if (!again) { break; }
    }
}
#endif

void __pthread_cleanup_push(struct __pthread_cleanup *c, void (*routine)(void *), void *argument)
{
    struct thread_record *t = current();
    *c = (struct __pthread_cleanup){routine, argument, t->cleanup};
    t->cleanup = c;
}
void __pthread_cleanup_pop(struct __pthread_cleanup *c, int execute)
{
    struct thread_record *t = current();
    t->cleanup = c->previous;
    if (execute) { c->routine(c->argument); }
}

int pthread_setcancelstate(int state, int *old)
{
    if (state != PTHREAD_CANCEL_ENABLE && state != PTHREAD_CANCEL_DISABLE) { return EINVAL; }
    struct thread_record *t = current();
    if (old) { *old = t->cancel_disabled ? PTHREAD_CANCEL_DISABLE : PTHREAD_CANCEL_ENABLE; }
    t->cancel_disabled = state == PTHREAD_CANCEL_DISABLE;
    return 0;
}
int pthread_setcanceltype(int type, int *old)
{
    if (old) { *old = PTHREAD_CANCEL_DEFERRED; }
    return type == PTHREAD_CANCEL_DEFERRED ? 0 : EINVAL; /* asynchronous cancellation is not offered */
}

#if defined(__aarch64__)
/* Leave the thread: cleanup handlers, then key destructors, then the
 * thread's entry frame returns value. */
static _Noreturn void leave(struct thread_record *t, void *value)
{
    t->exiting = true;
    while (t->cleanup) {
        struct __pthread_cleanup *c = t->cleanup;
        t->cleanup = c->previous;
        c->routine(c->argument);
    }
    run_destructors(t);
    t->value = value;
    if (t == &main_record) { exit(0); }
    longjmp(t->exit, 1);
}
void pthread_testcancel(void)
{
    struct thread_record *t = current();
    if (t->cancel_pending && !t->cancel_disabled && !t->exiting) { leave(t, PTHREAD_CANCELED); }
}
_Noreturn void pthread_exit(void *value) { leave(current(), value); }
int pthread_cancel(pthread_t id)
{
    int error = pthread_mutex_lock(&threads_lock);
    if (error) { return error; }
    struct thread_record *t = threads;
    while (t && t->id != id) { t = t->next; }
    if (t) { t->cancel_pending = true; }
    (void)pthread_mutex_unlock(&threads_lock);
    return t ? 0 : ESRCH;
}
#else
void pthread_testcancel(void) {}
_Noreturn void pthread_exit(void *value)
{
    (void)value;
    exit(0);
}
int pthread_cancel(pthread_t id)
{
    (void)id;
    return ENOTSUP;
}
#endif

/* ---- condition variables ---- */
int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attributes)
{
    *cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    if (attributes) { cond->clock = attributes->clock; }
    return 0;
}
int pthread_cond_destroy(pthread_cond_t *cond) { return __atomic_load_n(&cond->waiters, __ATOMIC_ACQUIRE) ? EBUSY : 0; }
static int64_t now_ms(int clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t)) { return -1; }
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* Waits are sliced so a pending cancellation is seen within 50 ms. */
static int cond_wait_until(pthread_cond_t *cond, pthread_mutex_t *mutex, int64_t deadline_ms)
{
    pthread_testcancel();
    uint32_t sequence = __atomic_load_n(&cond->sequence, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&cond->waiters, 1, __ATOMIC_SEQ_CST);
    int error = pthread_mutex_unlock(mutex);
    if (error) {
        __atomic_sub_fetch(&cond->waiters, 1, __ATOMIC_RELAXED);
        return error;
    }
    int64_t status = 0;
    bool timed_out = false;
    for (;;) {
        unsigned slice = 50;
        if (deadline_ms >= 0) {
            int64_t left = deadline_ms - now_ms(cond->clock);
            if (left <= 0) {
                timed_out = true;
                break;
            }
            if (left < slice) { slice = (unsigned)left; }
        }
        status = uos_futex_wait(&cond->sequence, sequence, slice);
        if (status == UOS_EFAULT || status == UOS_ERROR) {
            /* The kernel refuses futex waits (EFAULT) in a process with no
             * other thread; nobody else can signal it, so sleep out the
             * slice. The condition variable itself was just written. */
            (void)uos_sleep_ms(slice);
            status = UOS_ETIMEDOUT;
        }
        /* Only a signal or broadcast moves the sequence; a timeout slice or
         * a spurious return keeps waiting until the deadline. */
        if (__atomic_load_n(&cond->sequence, __ATOMIC_SEQ_CST) != sequence) { break; }
        if (status != UOS_ETIMEDOUT && status != UOS_EAGAIN && status != UOS_EINTR && status) { break; }
        struct thread_record *t = current();
        if (t->cancel_pending && !t->cancel_disabled) { break; }
    }
    error = pthread_mutex_lock(mutex);
    __atomic_sub_fetch(&cond->waiters, 1, __ATOMIC_RELAXED);
    if (error) { return error; }
    pthread_testcancel();
    if (timed_out) { return ETIMEDOUT; }
    return status == UOS_EAGAIN || status == UOS_EINTR || status == UOS_ETIMEDOUT ? 0 : thread_error(status);
}
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) { return cond_wait_until(cond, mutex, -1); }
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *at)
{
    if (!at || at->tv_nsec < 0 || at->tv_nsec >= 1000000000) { return EINVAL; }
    return cond_wait_until(cond, mutex, (int64_t)at->tv_sec * 1000 + at->tv_nsec / 1000000);
}
static int cond_wake(pthread_cond_t *cond, unsigned count)
{
    __atomic_add_fetch(&cond->sequence, 1, __ATOMIC_SEQ_CST);
#if defined(__aarch64__)
    if (!__atomic_load_n(&cond->waiters, __ATOMIC_SEQ_CST)) { return 0; }
    int64_t status = uos_futex_wake(&cond->sequence, count);
    return status < 0 ? thread_error(status) : 0;
#else
    (void)count;
    return 0;
#endif
}
int pthread_cond_signal(pthread_cond_t *cond) { return cond_wake(cond, 1); }
int pthread_cond_broadcast(pthread_cond_t *cond) { return cond_wake(cond, UINT32_MAX); }

int pthread_once(pthread_once_t *control, void (*initialize)(void))
{
    uint32_t state = 0;
    if (__atomic_compare_exchange_n(&control->state, &state, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
        initialize();
        __atomic_store_n(&control->state, 2, __ATOMIC_RELEASE);
#if defined(__aarch64__)
        (void)uos_futex_wake(&control->state, UINT32_MAX);
#endif
        return 0;
    }
    while (state != 2) {
        int64_t status = uos_futex_wait(&control->state, 1, UOS_WAIT_MAX_MS);
        if (status && status != UOS_EAGAIN && status != UOS_EINTR && status != UOS_ETIMEDOUT) {
            return thread_error(status);
        }
        state = __atomic_load_n(&control->state, __ATOMIC_ACQUIRE);
    }
    return 0;
}

/* ---- read-write locks ---- */
int pthread_rwlock_init(pthread_rwlock_t *lock, const pthread_rwlockattr_t *attributes)
{
    (void)attributes;
    *lock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
    return 0;
}
int pthread_rwlock_destroy(pthread_rwlock_t *lock)
{
    int error = pthread_mutex_lock(&lock->lock);
    if (error) { return error; }
    bool busy = lock->writer || lock->readers || lock->waiting_writers;
    int unlock_error = pthread_mutex_unlock(&lock->lock);
    return busy ? EBUSY : unlock_error;
}
static int rwlock_take(pthread_rwlock_t *lock, bool write, bool wait)
{
    int error = pthread_mutex_lock(&lock->lock);
    if (error) { return error; }
    pthread_t self = pthread_self();
    if (lock->writer == self) {
        (void)pthread_mutex_unlock(&lock->lock);
        return EDEADLK;
    }
    bool blocked = lock->writer || (write ? lock->readers : lock->waiting_writers);
    if (blocked && !wait) {
        (void)pthread_mutex_unlock(&lock->lock);
        return EBUSY;
    }
    if (write) { ++lock->waiting_writers; }
    while (lock->writer || (write ? lock->readers : lock->waiting_writers)) {
        error = pthread_cond_wait(&lock->changed, &lock->lock);
        if (error) { break; }
    }
    if (write) { --lock->waiting_writers; }
    if (!error) {
        if (write) {
            lock->writer = self;
        } else if (lock->readers == UINT32_MAX) {
            error = EAGAIN;
        } else {
            ++lock->readers;
        }
    }
    (void)pthread_mutex_unlock(&lock->lock);
    return error;
}
int pthread_rwlock_rdlock(pthread_rwlock_t *lock) { return rwlock_take(lock, false, true); }
int pthread_rwlock_wrlock(pthread_rwlock_t *lock) { return rwlock_take(lock, true, true); }
int pthread_rwlock_tryrdlock(pthread_rwlock_t *lock) { return rwlock_take(lock, false, false); }
int pthread_rwlock_trywrlock(pthread_rwlock_t *lock) { return rwlock_take(lock, true, false); }
int pthread_rwlock_unlock(pthread_rwlock_t *lock)
{
    int error = pthread_mutex_lock(&lock->lock);
    if (error) { return error; }
    if (lock->writer == pthread_self()) {
        lock->writer = 0;
    } else if (lock->readers) {
        --lock->readers;
    } else {
        error = EPERM;
    }
    if (!error && !lock->readers) { error = pthread_cond_broadcast(&lock->changed); }
    (void)pthread_mutex_unlock(&lock->lock);
    return error;
}

/* ---- barriers and spin locks (task 575) ---- */
int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *attributes, unsigned count)
{
    (void)attributes;
    if (!count) { return EINVAL; }
    *b = (pthread_barrier_t){PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, count, 0, 0};
    return 0;
}
int pthread_barrier_destroy(pthread_barrier_t *b) { return b->waiting ? EBUSY : 0; }
int pthread_barrier_wait(pthread_barrier_t *b)
{
    int error = pthread_mutex_lock(&b->lock);
    if (error) { return error; }
    unsigned cycle = b->cycle;
    if (++b->waiting == b->count) {
        b->waiting = 0;
        ++b->cycle;
        error = pthread_cond_broadcast(&b->released);
        (void)pthread_mutex_unlock(&b->lock);
        return error ? error : PTHREAD_BARRIER_SERIAL_THREAD;
    }
    while (cycle == b->cycle && !error) { error = pthread_cond_wait(&b->released, &b->lock); }
    (void)pthread_mutex_unlock(&b->lock);
    return error;
}
int pthread_spin_init(pthread_spinlock_t *lock, int shared)
{
    (void)shared;
    *lock = 0;
    return 0;
}
int pthread_spin_destroy(pthread_spinlock_t *lock) { return *lock ? EBUSY : 0; }
int pthread_spin_trylock(pthread_spinlock_t *lock)
{ return __atomic_exchange_n((uint32_t *)lock, 1, __ATOMIC_ACQUIRE) ? EBUSY : 0; }
int pthread_spin_lock(pthread_spinlock_t *lock)
{
    for (unsigned spins = 0; __atomic_exchange_n((uint32_t *)lock, 1, __ATOMIC_ACQUIRE); ++spins) {
        if (spins > 64) { (void)uos_yield(); }
    }
    return 0;
}
int pthread_spin_unlock(pthread_spinlock_t *lock)
{
    __atomic_store_n((uint32_t *)lock, 0, __ATOMIC_RELEASE);
    return 0;
}

/* ---- threads ---- */
#if defined(__aarch64__)
static int thread_entry(void *argument)
{
    struct thread_record *thread = argument;
    void *value = NULL;
    if (!setjmp(thread->exit)) {
        value = thread->entry(thread->argument);
        thread->exiting = true;
        run_destructors(thread);
    } else {
        value = thread->value;
    }
    int error = pthread_mutex_lock(&threads_lock);
    if (error) { return error; }
    thread->value = value;
    thread->finished = true;
    bool detached = thread->detached;
    if (detached) {
        struct thread_record **link = &threads;
        while (*link && *link != thread) { link = &(*link)->next; }
        if (*link) { *link = thread->next; }
    }
    (void)pthread_mutex_unlock(&threads_lock);
    if (detached) { free(thread); }
    return 0;
}

int pthread_create(pthread_t *id, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument)
{
    if (!id || !entry) { return EINVAL; }
    if (attributes && attributes->stacksize > UOS_THREAD_STACK_PAGES * 4096) { return EINVAL; }
    struct thread_record *thread = malloc(sizeof(*thread));
    if (!thread) { return ENOMEM; }
    memset(thread, 0, sizeof(*thread));
    thread->creator = pthread_self();
    thread->entry = entry;
    thread->argument = argument;
    int error = pthread_mutex_lock(&threads_lock);
    if (error) {
        free(thread);
        return error;
    }
    int64_t status = uos_thread_create(thread_entry, thread, 0);
    if (status > 0) {
        thread->id = (pthread_t)status;
        thread->next = threads;
        threads = thread;
        *id = thread->id;
    }
    (void)pthread_mutex_unlock(&threads_lock);
    if (status <= 0) {
        free(thread);
        return status ? thread_error(status) : EAGAIN;
    }
    if (attributes && attributes->detachstate == PTHREAD_CREATE_DETACHED) { (void)pthread_detach(*id); }
    return 0;
}

static int thread_finish(pthread_t id, void **value, bool detach)
{
    pthread_t self = pthread_self();
    if (id == self) { return detach ? ENOTSUP : EDEADLK; }
    if (!detach) { pthread_testcancel(); }
    int error = pthread_mutex_lock(&threads_lock);
    if (error) { return error; }
    struct thread_record **link = &threads;
    while (*link && (*link)->id != id) { link = &(*link)->next; }
    struct thread_record *thread = *link;
    if (!thread || thread->creator != self) {
        (void)pthread_mutex_unlock(&threads_lock);
        return thread ? ENOTSUP : ESRCH;
    }
    if (detach) {
        int64_t status = uos_call2(UOS_SYS_THREAD_JOIN, id, UOS_THREAD_DETACH);
        if (status < 0) {
            (void)pthread_mutex_unlock(&threads_lock);
            return thread_error(status);
        }
        thread->detached = true;
        bool finished = thread->finished;
        if (finished) { *link = thread->next; }
        (void)pthread_mutex_unlock(&threads_lock);
        if (finished) { free(thread); }
        return 0;
    }
    (void)pthread_mutex_unlock(&threads_lock);
    int64_t status = uos_thread_join(id);
    if (status < 0) { return thread_error(status); }
    (void)pthread_mutex_lock(&threads_lock);
    link = &threads;
    while (*link && *link != thread) { link = &(*link)->next; }
    if (*link) { *link = thread->next; }
    if (value) { *value = thread->value; }
    (void)pthread_mutex_unlock(&threads_lock);
    free(thread);
    return 0;
}
int pthread_join(pthread_t id, void **value) { return thread_finish(id, value, false); }
int pthread_detach(pthread_t id) { return thread_finish(id, NULL, true); }
#else
int pthread_create(pthread_t *id, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument)
{
    (void)id;
    (void)attributes;
    (void)entry;
    (void)argument;
    return ENOTSUP;
}
int pthread_join(pthread_t id, void **value)
{
    (void)id;
    (void)value;
    return ENOTSUP;
}
int pthread_detach(pthread_t id)
{
    (void)id;
    return ENOTSUP;
}
#endif
