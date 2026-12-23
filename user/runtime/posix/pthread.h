#ifndef OUROS_PTHREAD_H
#define OUROS_PTHREAD_H
#include "uos_mutex.h"

typedef uint64_t pthread_t;
typedef struct {
    struct uos_mutex lock;
} pthread_mutex_t;
typedef struct {
    uint32_t sequence, waiters;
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
    unsigned reserved;
} pthread_attr_t;
typedef pthread_attr_t pthread_mutexattr_t;
typedef pthread_attr_t pthread_condattr_t;
typedef pthread_attr_t pthread_rwlockattr_t;

#define PTHREAD_MUTEX_INITIALIZER {0}
#define PTHREAD_COND_INITIALIZER {0}
#define PTHREAD_RWLOCK_INITIALIZER {0}
#define PTHREAD_ONCE_INIT {0}

int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_detach(pthread_t);
pthread_t pthread_self(void);
int pthread_equal(pthread_t, pthread_t);
int pthread_once(pthread_once_t *, void (*)(void));
int pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int pthread_mutex_destroy(pthread_mutex_t *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_trylock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int pthread_cond_destroy(pthread_cond_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_signal(pthread_cond_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_rwlock_init(pthread_rwlock_t *, const pthread_rwlockattr_t *);
int pthread_rwlock_destroy(pthread_rwlock_t *);
int pthread_rwlock_rdlock(pthread_rwlock_t *);
int pthread_rwlock_wrlock(pthread_rwlock_t *);
int pthread_rwlock_unlock(pthread_rwlock_t *);
#endif
