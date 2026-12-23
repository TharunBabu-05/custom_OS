#include <errno.h>
#include <pthread.h>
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
        default: return EINVAL;
    }
}

pthread_t pthread_self(void) { return (pthread_t)uos_gettid(); }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes)
{
    if (attributes) { return ENOTSUP; }
    *mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *mutex)
{ return __atomic_load_n(&mutex->lock.word, __ATOMIC_RELAXED) ? EBUSY : 0; }
int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    int64_t status;
    do {
        status = uos_mutex_lock(&mutex->lock);
    } while (status == UOS_ETIMEDOUT || status == UOS_EINTR);
    return thread_error(status);
}
int pthread_mutex_trylock(pthread_mutex_t *mutex)
{
    uint32_t unlocked = 0;
    return __atomic_compare_exchange_n(&mutex->lock.word, &unlocked, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)
        ? 0
        : EBUSY;
}
int pthread_mutex_unlock(pthread_mutex_t *mutex) { return thread_error(uos_mutex_unlock(&mutex->lock)); }

int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attributes)
{
    if (attributes) { return ENOTSUP; }
    *cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    return 0;
}
int pthread_cond_destroy(pthread_cond_t *cond) { return __atomic_load_n(&cond->waiters, __ATOMIC_ACQUIRE) ? EBUSY : 0; }
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    uint32_t sequence = __atomic_load_n(&cond->sequence, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&cond->waiters, 1, __ATOMIC_SEQ_CST);
    int error = pthread_mutex_unlock(mutex);
    if (error) {
        __atomic_sub_fetch(&cond->waiters, 1, __ATOMIC_RELAXED);
        return error;
    }
    int64_t status;
    do {
        status = uos_futex_wait(&cond->sequence, sequence, UOS_WAIT_MAX_MS);
    } while (status == UOS_ETIMEDOUT);
    error = pthread_mutex_lock(mutex);
    __atomic_sub_fetch(&cond->waiters, 1, __ATOMIC_RELAXED);
    if (error) { return error; }
    return status == UOS_EAGAIN || status == UOS_EINTR ? 0 : thread_error(status);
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

int pthread_rwlock_init(pthread_rwlock_t *lock, const pthread_rwlockattr_t *attributes)
{
    if (attributes) { return ENOTSUP; }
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
static int rwlock_take(pthread_rwlock_t *lock, bool write)
{
    int error = pthread_mutex_lock(&lock->lock);
    if (error) { return error; }
    pthread_t self = pthread_self();
    if (lock->writer == self) {
        (void)pthread_mutex_unlock(&lock->lock);
        return EDEADLK;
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
int pthread_rwlock_rdlock(pthread_rwlock_t *lock) { return rwlock_take(lock, false); }
int pthread_rwlock_wrlock(pthread_rwlock_t *lock) { return rwlock_take(lock, true); }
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

#if defined(__aarch64__)
struct thread_record {
    struct thread_record *next;
    pthread_t id, creator;
    void *(*entry)(void *);
    void *argument, *value;
    bool finished, detached;
};
static struct thread_record *threads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;

static int thread_entry(void *argument)
{
    struct thread_record *thread = argument;
    void *value = thread->entry(thread->argument);
    int error = pthread_mutex_lock(&threads_lock);
    if (error) { return error; }
    thread->value = value;
    thread->finished = true;
    bool detached = thread->detached;
    (void)pthread_mutex_unlock(&threads_lock);
    if (detached) { free(thread); }
    return 0;
}

int pthread_create(pthread_t *id, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument)
{
    if (attributes) { return ENOTSUP; }
    if (!id || !entry) { return EINVAL; }
    struct thread_record *thread = malloc(sizeof(*thread));
    if (!thread) { return ENOMEM; }
    *thread = (struct thread_record){.creator = pthread_self(), .entry = entry, .argument = argument};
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
    return 0;
}

static int thread_finish(pthread_t id, void **value, bool detach)
{
    pthread_t self = pthread_self();
    if (id == self) { return detach ? ENOTSUP : EDEADLK; }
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
        *link = thread->next;
        thread->detached = true;
        bool finished = thread->finished;
        (void)pthread_mutex_unlock(&threads_lock);
        if (finished) { free(thread); }
        return 0;
    }
    *link = thread->next;
    (void)pthread_mutex_unlock(&threads_lock);
    int64_t status = uos_thread_join(id);
    if (status < 0) {
        (void)pthread_mutex_lock(&threads_lock);
        thread->next = threads;
        threads = thread;
        (void)pthread_mutex_unlock(&threads_lock);
        return thread_error(status);
    }
    (void)pthread_mutex_lock(&threads_lock);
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
