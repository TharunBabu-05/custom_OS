#ifndef OUROS_PTHREAD_H
#define OUROS_PTHREAD_H
#include "uos_mutex.h"
#include <time.h>

typedef uint64_t pthread_t;
typedef struct {
    struct uos_mutex lock;
    int type;
    unsigned count;
    pthread_t owner;
    unsigned flags; /* robust state (task 578) */
} pthread_mutex_t;
typedef struct {
    uint32_t sequence, waiters;
    int clock;
} pthread_cond_t;
typedef struct {
    uint32_t state;
} pthread_once_t;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned readers, waiting_writers;
    pthread_t writer;
} pthread_rwlock_t;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t released;
    unsigned count, waiting, cycle;
} pthread_barrier_t;
typedef volatile uint32_t pthread_spinlock_t;
typedef unsigned pthread_key_t;
/* Task 575: attributes. Stacks are fixed at UOS_THREAD_STACK_PAGES; a
 * requested size above that is refused. */
typedef struct {
    int detachstate;
    size_t stacksize;
} pthread_attr_t;
/* Task 578: a process-shared mutex or condition variable works in memory
 * that processes share (shm_open, memfd_create or MAP_SHARED anonymous
 * memory). A robust mutex is owned by the kernel: when its owner exits, the
 * next locker gets EOWNERDEAD, and must call pthread_mutex_consistent()
 * before unlocking, or the mutex becomes ENOTRECOVERABLE. */
typedef struct {
    int type, pshared, robust;
} pthread_mutexattr_t;
typedef struct {
    int clock, pshared;
} pthread_condattr_t;
typedef struct {
    unsigned reserved;
} pthread_rwlockattr_t;
typedef struct {
    unsigned reserved;
} pthread_barrierattr_t;

#define PTHREAD_MUTEX_INITIALIZER {{0}, 0, 0, 0, 0}
#define PTHREAD_COND_INITIALIZER {0, 0, 0}
#define PTHREAD_RWLOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0}
#define PTHREAD_ONCE_INIT {0}
enum { PTHREAD_MUTEX_NORMAL, PTHREAD_MUTEX_ERRORCHECK, PTHREAD_MUTEX_RECURSIVE, PTHREAD_MUTEX_DEFAULT = 0 };
enum { PTHREAD_CREATE_JOINABLE, PTHREAD_CREATE_DETACHED };
enum { PTHREAD_CANCEL_ENABLE, PTHREAD_CANCEL_DISABLE };
enum { PTHREAD_CANCEL_DEFERRED, PTHREAD_CANCEL_ASYNCHRONOUS };
enum { PTHREAD_PROCESS_PRIVATE, PTHREAD_PROCESS_SHARED };
enum { PTHREAD_MUTEX_STALLED, PTHREAD_MUTEX_ROBUST };
enum { PTHREAD_KEYS_MAX = 64, PTHREAD_DESTRUCTOR_ITERATIONS = 4, PTHREAD_STACK_MIN = 4096 };
#define PTHREAD_BARRIER_SERIAL_THREAD (-1)
#define PTHREAD_CANCELED ((void *)-1)

int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_detach(pthread_t);
_Noreturn void pthread_exit(void *);
pthread_t pthread_self(void);
int pthread_equal(pthread_t, pthread_t);
int pthread_once(pthread_once_t *, void (*)(void));
int pthread_attr_init(pthread_attr_t *);
int pthread_attr_destroy(pthread_attr_t *);
int pthread_attr_setdetachstate(pthread_attr_t *, int);
int pthread_attr_getdetachstate(const pthread_attr_t *, int *);
int pthread_attr_setstacksize(pthread_attr_t *, size_t);
int pthread_attr_getstacksize(const pthread_attr_t *, size_t *);
int pthread_mutexattr_init(pthread_mutexattr_t *);
int pthread_mutexattr_destroy(pthread_mutexattr_t *);
int pthread_mutexattr_settype(pthread_mutexattr_t *, int);
int pthread_mutexattr_setpshared(pthread_mutexattr_t *, int);
int pthread_mutexattr_getpshared(const pthread_mutexattr_t *, int *);
int pthread_mutexattr_setrobust(pthread_mutexattr_t *, int);
int pthread_mutexattr_getrobust(const pthread_mutexattr_t *, int *);
int pthread_mutex_consistent(pthread_mutex_t *);
int pthread_condattr_setpshared(pthread_condattr_t *, int);
int pthread_condattr_getpshared(const pthread_condattr_t *, int *);
int pthread_mutexattr_gettype(const pthread_mutexattr_t *, int *);
int pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int pthread_mutex_destroy(pthread_mutex_t *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_trylock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_condattr_init(pthread_condattr_t *);
int pthread_condattr_destroy(pthread_condattr_t *);
int pthread_condattr_setclock(pthread_condattr_t *, clockid_t);
int pthread_condattr_getclock(const pthread_condattr_t *, clockid_t *);
int pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int pthread_cond_destroy(pthread_cond_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
int pthread_cond_signal(pthread_cond_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_rwlock_init(pthread_rwlock_t *, const pthread_rwlockattr_t *);
int pthread_rwlock_destroy(pthread_rwlock_t *);
int pthread_rwlock_rdlock(pthread_rwlock_t *);
int pthread_rwlock_wrlock(pthread_rwlock_t *);
int pthread_rwlock_tryrdlock(pthread_rwlock_t *);
int pthread_rwlock_trywrlock(pthread_rwlock_t *);
int pthread_rwlock_unlock(pthread_rwlock_t *);
int pthread_barrier_init(pthread_barrier_t *, const pthread_barrierattr_t *, unsigned);
int pthread_barrier_destroy(pthread_barrier_t *);
int pthread_barrier_wait(pthread_barrier_t *);
int pthread_spin_init(pthread_spinlock_t *, int);
int pthread_spin_destroy(pthread_spinlock_t *);
int pthread_spin_lock(pthread_spinlock_t *);
int pthread_spin_trylock(pthread_spinlock_t *);
int pthread_spin_unlock(pthread_spinlock_t *);
int pthread_key_create(pthread_key_t *, void (*)(void *));
int pthread_key_delete(pthread_key_t);
void *pthread_getspecific(pthread_key_t);
int pthread_setspecific(pthread_key_t, const void *);
/* Deferred cancellation only: a cancelled thread stops at its next
 * cancellation point (pthread_testcancel, join, condition and barrier-free
 * waits), runs its cleanup handlers and key destructors, and exits with
 * PTHREAD_CANCELED. */
int pthread_cancel(pthread_t);
int pthread_setcancelstate(int, int *);
int pthread_setcanceltype(int, int *);
void pthread_testcancel(void);
struct __pthread_cleanup {
    void (*routine)(void *);
    void *argument;
    struct __pthread_cleanup *previous;
};
void __pthread_cleanup_push(struct __pthread_cleanup *, void (*)(void *), void *);
void __pthread_cleanup_pop(struct __pthread_cleanup *, int);
#define pthread_cleanup_push(routine, argument) \
    { \
        struct __pthread_cleanup __cleanup; \
        __pthread_cleanup_push(&__cleanup, (routine), (argument));
#define pthread_cleanup_pop(execute) \
    __pthread_cleanup_pop(&__cleanup, (execute)); \
    }
#endif
