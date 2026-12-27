/* pthchk: POSIX thread conformance and stress (task 575). Attributes,
 * mutex types, timed condition waits, read-write try locks, barriers, spin
 * locks, thread-specific keys with destructors, pthread_exit, cleanup
 * handlers and deferred cancellation; then eight threads hammering malloc
 * and stdio at once. One line per case; a PASS line when all pass. */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static unsigned cases, failures;
static void check(bool good, const char *what)
{
    ++cases;
    if (!good) { ++failures; }
    printf("%s %02u %s\n", good ? "ok" : "FAIL", cases, what);
}
static int64_t ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void *nothing(void *a) { return a; }
static pthread_mutex_t recursive, checking;
static void *try_recursive(void *a)
{
    (void)a;
    return (void *)(uintptr_t)pthread_mutex_trylock(&recursive);
}
static void *unlock_checking(void *a)
{
    (void)a;
    return (void *)(uintptr_t)pthread_mutex_unlock(&checking);
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int flag;
static void *signal_later(void *a)
{
    (void)a;
    struct timespec t = {0, 30000000};
    nanosleep(&t, NULL);
    pthread_mutex_lock(&lock);
    flag = 1;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static void *try_read(void *a)
{
    (void)a;
    return (void *)(uintptr_t)pthread_rwlock_tryrdlock(&rw);
}

static pthread_barrier_t barrier;
static unsigned serial[100], phase_count[100];
static void *barrier_worker(void *a)
{
    (void)a;
    for (unsigned round = 0; round < 100; ++round) {
        __atomic_add_fetch(&phase_count[round], 1, __ATOMIC_RELAXED);
        int r = pthread_barrier_wait(&barrier);
        if (r == PTHREAD_BARRIER_SERIAL_THREAD) { __atomic_add_fetch(&serial[round], 1, __ATOMIC_RELAXED); }
        if (__atomic_load_n(&phase_count[round], __ATOMIC_RELAXED) != 8) { return (void *)1; }
    }
    return NULL;
}

static pthread_spinlock_t spin;
static unsigned spin_total;
static void *spin_worker(void *a)
{
    (void)a;
    for (unsigned i = 0; i < 10000; ++i) {
        pthread_spin_lock(&spin);
        ++spin_total;
        pthread_spin_unlock(&spin);
    }
    return NULL;
}

static pthread_key_t key;
static unsigned destroyed, destroyed_sum;
static void destroy(void *value)
{
    __atomic_add_fetch(&destroyed, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&destroyed_sum, (unsigned)(uintptr_t)value, __ATOMIC_RELAXED);
}
static void *key_worker(void *a)
{
    pthread_setspecific(key, a);
    struct timespec t = {0, 5000000};
    nanosleep(&t, NULL);
    return pthread_getspecific(key) == a ? NULL : (void *)1;
}

static char order[8];
static unsigned order_n;
static void note(void *c) { order[order_n++] = *(char *)c; }
static void deeper(void) { pthread_exit((void *)42); }
static void *exit_worker(void *a)
{
    (void)a;
    static char x = 'x', y = 'y';
    pthread_cleanup_push(note, &x);
    pthread_cleanup_push(note, &y);
    deeper();
    pthread_cleanup_pop(0);
    pthread_cleanup_pop(0);
    return NULL;
}

static int cancel_cleaned;
static void cancelled_cleanup(void *a)
{
    (void)a;
    cancel_cleaned = 1;
    pthread_mutex_unlock(&lock);
}
static void *cancel_waiter(void *a)
{
    (void)a;
    pthread_mutex_lock(&lock);
    pthread_cleanup_push(cancelled_cleanup, NULL);
    for (;;) { pthread_cond_wait(&cond, &lock); }
    pthread_cleanup_pop(1);
    return NULL;
}
static volatile int disabled_ran;
static void *disabled_worker(void *a)
{
    (void)a;
    int old;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
    struct timespec t = {0, 80000000};
    nanosleep(&t, NULL);
    pthread_testcancel();
    disabled_ran = 1; /* still running: cancellation was held */
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
    pthread_testcancel();
    disabled_ran = 2; /* never reached */
    return NULL;
}

static pthread_once_t once = PTHREAD_ONCE_INIT;
static unsigned once_runs;
static void once_init(void) { __atomic_add_fetch(&once_runs, 1, __ATOMIC_RELAXED); }
static void *once_worker(void *a)
{
    (void)a;
    pthread_once(&once, once_init);
    return NULL;
}

/* Eight threads hammer malloc and stdio together: every block keeps its
 * pattern and every printed line arrives whole. */
static void *hammer(void *a)
{
    unsigned id = (unsigned)(uintptr_t)a, seed = id * 2654435761u + 1, bad = 0;
    for (unsigned i = 0; i < 1500; ++i) {
        seed = seed * 1103515245u + 12345u;
        size_t n = 1 + (seed >> 16) % 600;
        unsigned char *p = malloc(n);
        if (!p) {
            ++bad;
            continue;
        }
        memset(p, (int)(id * 31 + i), n);
        char text[48];
        snprintf(text, sizeof(text), "%u:%u:%zu", id, i, n);
        unsigned a1, a2;
        size_t a3;
        if (sscanf(text, "%u:%u:%zu", &a1, &a2, &a3) != 3 || a1 != id || a2 != i || a3 != n) { ++bad; }
        for (size_t j = 0; j < n; ++j) { bad += p[j] != (unsigned char)(id * 31 + i); }
        free(p);
        if (i % 75 == 0) { printf("hammer thread=%u step=%04u check=%08x\n", id, i, (id * 40503u) ^ i); }
    }
    return (void *)(uintptr_t)bad;
}

int main(void)
{
    pthread_attr_t attr;
    size_t stack = 0;
    int state = -1;
    pthread_t t, many[8];
    void *value;
    check(
        !pthread_attr_init(&attr) && !pthread_attr_getstacksize(&attr, &stack) && stack == 16384 &&
            pthread_attr_setstacksize(&attr, 1 << 20) == EINVAL && !pthread_attr_getdetachstate(&attr, &state) &&
            state == PTHREAD_CREATE_JOINABLE,
        "attributes report the fixed stack and refuse a larger one");
    check(
        !pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) && !pthread_create(&t, &attr, nothing, NULL) &&
            pthread_join(t, &value) != 0,
        "a thread created detached cannot be joined");

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&recursive, &ma);
    bool nested = !pthread_mutex_lock(&recursive) && !pthread_mutex_lock(&recursive) && !pthread_mutex_lock(&recursive);
    check(
        nested && !pthread_create(&t, NULL, try_recursive, NULL) && !pthread_join(t, &value) &&
            (uintptr_t)value == EBUSY,
        "a recursive mutex nests and stays held for others");
    check(
        !pthread_mutex_unlock(&recursive) && !pthread_mutex_unlock(&recursive) && !pthread_mutex_unlock(&recursive) &&
            pthread_mutex_unlock(&recursive) == EPERM && !pthread_mutex_trylock(&recursive) &&
            !pthread_mutex_unlock(&recursive),
        "it is released after as many unlocks");
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&checking, &ma);
    check(
        !pthread_mutex_lock(&checking) && pthread_mutex_lock(&checking) == EDEADLK,
        "an error-checking mutex refuses relocking");
    check(
        !pthread_create(&t, NULL, unlock_checking, NULL) && !pthread_join(t, &value) && (uintptr_t)value == EPERM &&
            !pthread_mutex_unlock(&checking),
        "and an unlock by another thread");
    int bad_type = pthread_mutexattr_settype(&ma, 9);
    check(bad_type == EINVAL, "an unknown mutex type is refused");

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    clockid_t clock = CLOCK_REALTIME;
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_condattr_getclock(&ca, &clock);
    pthread_cond_t timed;
    pthread_cond_init(&timed, &ca);
    struct timespec at;
    clock_gettime(CLOCK_MONOTONIC, &at);
    at.tv_nsec += 100000000;
    if (at.tv_nsec >= 1000000000) {
        at.tv_nsec -= 1000000000;
        ++at.tv_sec;
    }
    int64_t start = ms();
    pthread_mutex_lock(&lock);
    int r = pthread_cond_timedwait(&timed, &lock, &at);
    pthread_mutex_unlock(&lock);
    int64_t waited = ms() - start;
    check(
        clock == CLOCK_MONOTONIC && r == ETIMEDOUT && waited >= 95 && waited < 2000,
        "a timed wait on the monotonic clock times out");
    clock_gettime(CLOCK_REALTIME, &at);
    at.tv_sec += 5;
    flag = 0;
    pthread_mutex_lock(&lock);
    pthread_create(&t, NULL, signal_later, NULL);
    start = ms();
    r = 0;
    while (!flag && !r) { r = pthread_cond_timedwait(&cond, &lock, &at); }
    pthread_mutex_unlock(&lock);
    pthread_join(t, NULL);
    check(!r && flag && ms() - start < 2000, "a signal ends a timed wait early");
    at.tv_nsec = 1000000000;
    check(pthread_cond_timedwait(&cond, &lock, &at) == EINVAL, "an invalid deadline is refused");

    check(
        !pthread_rwlock_wrlock(&rw) && !pthread_create(&t, NULL, try_read, NULL) && !pthread_join(t, &value) &&
            (uintptr_t)value == EBUSY && !pthread_rwlock_unlock(&rw),
        "tryrdlock fails while a writer holds the lock");
    check(
        !pthread_rwlock_rdlock(&rw) && !pthread_rwlock_tryrdlock(&rw) && pthread_rwlock_trywrlock(&rw) != 0 &&
            !pthread_rwlock_unlock(&rw) && !pthread_rwlock_unlock(&rw) && !pthread_rwlock_trywrlock(&rw) &&
            !pthread_rwlock_unlock(&rw),
        "readers share and trywrlock waits for none");

    pthread_barrier_init(&barrier, NULL, 8);
    bool made = true;
    for (unsigned i = 0; i < 8; ++i) { made = made && !pthread_create(&many[i], NULL, barrier_worker, NULL); }
    uintptr_t broken = 0;
    for (unsigned i = 0; i < 8; ++i) {
        pthread_join(many[i], &value);
        broken |= (uintptr_t)value;
    }
    unsigned serials = 0;
    for (unsigned i = 0; i < 100; ++i) { serials += serial[i] == 1; }
    check(made && !broken && serials == 100, "8 threads crossed a barrier 100 times, one serial thread each time");
    check(
        !pthread_barrier_destroy(&barrier) && pthread_barrier_init(&barrier, NULL, 0) == EINVAL,
        "a barrier needs a count");

    pthread_spin_init(&spin, PTHREAD_PROCESS_PRIVATE);
    for (unsigned i = 0; i < 4; ++i) { pthread_create(&many[i], NULL, spin_worker, NULL); }
    for (unsigned i = 0; i < 4; ++i) { pthread_join(many[i], NULL); }
    check(
        spin_total == 40000 && !pthread_spin_trylock(&spin) && pthread_spin_trylock(&spin) == EBUSY &&
            !pthread_spin_unlock(&spin),
        "a spin lock serializes 40000 increments from 4 threads");

    check(!pthread_key_create(&key, destroy), "a key is created");
    uintptr_t key_bad = 0;
    for (unsigned i = 0; i < 8; ++i) { pthread_create(&many[i], NULL, key_worker, (void *)(uintptr_t)(i + 1)); }
    for (unsigned i = 0; i < 8; ++i) {
        pthread_join(many[i], &value);
        key_bad |= (uintptr_t)value;
    }
    check(!key_bad, "each thread sees its own value");
    check(destroyed == 8 && destroyed_sum == 36, "the destructor ran once per thread with its value");
    check(
        !pthread_setspecific(key, (void *)7) && pthread_getspecific(key) == (void *)7 &&
            !pthread_setspecific(key, NULL),
        "the main thread has its own value");
    check(
        !pthread_key_delete(key) && pthread_setspecific(key, (void *)1) == EINVAL && pthread_key_delete(key) == EINVAL,
        "a deleted key is refused");

    check(
        !pthread_create(&t, NULL, exit_worker, NULL) && !pthread_join(t, &value) && value == (void *)42,
        "pthread_exit from a nested call hands its value to join");
    check(order_n == 2 && order[0] == 'y' && order[1] == 'x', "cleanup handlers run last pushed first");

    pthread_create(&t, NULL, cancel_waiter, NULL);
    struct timespec pause = {0, 50000000};
    nanosleep(&pause, NULL);
    check(
        !pthread_cancel(t) && !pthread_join(t, &value) && value == PTHREAD_CANCELED,
        "cancelling a thread blocked in a condition wait ends it with PTHREAD_CANCELED");
    check(
        cancel_cleaned && !pthread_mutex_trylock(&lock) && !pthread_mutex_unlock(&lock),
        "its cleanup handler released the mutex it held");
    pthread_create(&t, NULL, disabled_worker, NULL);
    nanosleep(&pause, NULL);
    pthread_cancel(t);
    check(
        !pthread_join(t, &value) && value == PTHREAD_CANCELED && disabled_ran == 1,
        "a disabled thread is cancelled only once it enables cancellation");
    check(
        pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL) == EINVAL && pthread_cancel(999999) == ESRCH,
        "asynchronous cancellation and unknown threads are refused");

    for (unsigned i = 0; i < 8; ++i) { pthread_create(&many[i], NULL, once_worker, NULL); }
    for (unsigned i = 0; i < 8; ++i) { pthread_join(many[i], NULL); }
    check(once_runs == 1, "pthread_once from 8 threads ran its routine once");

    uintptr_t damage = 0;
    for (unsigned i = 0; i < 8; ++i) { made = !pthread_create(&many[i], NULL, hammer, (void *)(uintptr_t)i) && made; }
    for (unsigned i = 0; i < 8; ++i) {
        pthread_join(many[i], &value);
        damage += (uintptr_t)value;
    }
    check(made && !damage, "8 threads hammered malloc, snprintf, sscanf and printf with no damage");

    if (failures) {
        printf("FAIL: pthchk %u of %u cases failed\n", failures, cases);
        return 1;
    }
    printf(
        "PASS: pthchk %u thread cases: attributes, mutex types, timed waits, rwlocks, barriers, spin locks, keys, "
        "exit, cleanup, cancellation and an 8-thread malloc and stdio hammer.\n",
        cases);
    return 0;
}
