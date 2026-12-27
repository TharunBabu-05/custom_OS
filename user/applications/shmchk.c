/* shmchk: shared memory between processes (task 578). Named objects with
 * shm_open, unnamed ones with memfd_create and MAP_SHARED anonymous memory,
 * sizes, bounds and private copies; a process-shared condition variable;
 * robust mutexes whose owner dies with and without a waiter; and a child
 * that streams `shmchk ring MiB` (default 1024) through a 1 MiB ring that
 * the parent checks, with only futex calls on the data path. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "user.h"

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
static int reap(pid_t child)
{
    int status = -1;
    return waitpid(child, &status, 0) == child ? status : -1;
}

/* ---- the ring: one producer, one consumer, 64-bit byte counters ---- */
enum { RING_BYTES = 1 << 20, CHUNK = 64 << 10 };
struct ring {
    volatile uint32_t head_word, tail_word; /* futex words: low bits of the counters */
    volatile uint32_t consumer_waiting, producer_waiting;
    volatile uint64_t head, tail;
    uint64_t producer_calls;
    unsigned char data[RING_BYTES];
};
static uint64_t pattern(uint64_t at) { return at * 0x9e3779b97f4a7c15ULL ^ (at >> 7); }

static void produce(struct ring *r, uint64_t total)
{
    static uint64_t chunk[CHUNK / 8];
    uint64_t calls = 0;
    for (uint64_t at = 0; at < total; at += CHUNK) {
        for (unsigned i = 0; i < CHUNK / 8; ++i) { chunk[i] = pattern(at / 8 + i); }
        for (;;) {
            uint64_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
            if (at - tail <= RING_BYTES - CHUNK) { break; }
            uint32_t seen = __atomic_load_n(&r->tail_word, __ATOMIC_ACQUIRE);
            __atomic_store_n(&r->producer_waiting, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&r->tail, __ATOMIC_SEQ_CST) == tail) {
                (void)uos_futex_wait(&r->tail_word, seen, 100);
                ++calls;
            }
            __atomic_store_n(&r->producer_waiting, 0, __ATOMIC_RELAXED);
        }
        memcpy(r->data + at % RING_BYTES, chunk, CHUNK);
        __atomic_store_n(&r->head, at + CHUNK, __ATOMIC_RELEASE);
        __atomic_add_fetch(&r->head_word, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&r->consumer_waiting, __ATOMIC_SEQ_CST)) {
            (void)uos_futex_wake(&r->head_word, 1);
            ++calls;
        }
    }
    r->producer_calls = calls;
}

static bool consume(struct ring *r, uint64_t total, uint64_t *calls)
{
    bool good = true;
    *calls = 0;
    for (uint64_t at = 0; at < total; at += CHUNK) {
        for (;;) {
            if (__atomic_load_n(&r->head, __ATOMIC_ACQUIRE) >= at + CHUNK) { break; }
            uint32_t seen = __atomic_load_n(&r->head_word, __ATOMIC_ACQUIRE);
            __atomic_store_n(&r->consumer_waiting, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&r->head, __ATOMIC_SEQ_CST) < at + CHUNK) {
                (void)uos_futex_wait(&r->head_word, seen, 100);
                ++*calls;
            }
            __atomic_store_n(&r->consumer_waiting, 0, __ATOMIC_RELAXED);
        }
        const uint64_t *words = (const uint64_t *)(r->data + at % RING_BYTES);
        for (unsigned i = 0; i < CHUNK / 8; ++i) { good = good && words[i] == pattern(at / 8 + i); }
        __atomic_store_n(&r->tail, at + CHUNK, __ATOMIC_RELEASE);
        __atomic_add_fetch(&r->tail_word, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&r->producer_waiting, __ATOMIC_SEQ_CST)) {
            (void)uos_futex_wake(&r->tail_word, 1);
            ++*calls;
        }
    }
    return good;
}

static int ring(unsigned mib)
{
    int fd = shm_open("/shmchk-ring", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, sizeof(struct ring))) {
        printf("FAIL ring object (%d)\n", errno);
        return 1;
    }
    struct ring *r = mmap(NULL, sizeof(struct ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void)shm_unlink("/shmchk-ring");
    if (r == MAP_FAILED) { return 1; }
    uint64_t total = (uint64_t)mib << 20, calls = 0;
    int64_t start = ms();
    pid_t child = fork();
    if (!child) {
        produce(r, total);
        _exit(0);
    }
    bool good = child > 0 && consume(r, total, &calls);
    int status = reap(child);
    int64_t took = ms() - start;
    printf(
        "ring bytes=%llu ms=%lld mib_per_s=%llu consumer_futex_calls=%llu producer_futex_calls=%llu\n",
        (unsigned long long)total, (long long)took,
        (unsigned long long)(took ? (uint64_t)mib * 1000 / (uint64_t)took : 0), (unsigned long long)calls,
        (unsigned long long)r->producer_calls);
    good = good && WIFEXITED(status) && !WEXITSTATUS(status);
    printf(
        good ? "PASS: shmchk ring passed %u MiB from a child through shared memory.\n"
             : "FAIL: shmchk ring data or child status wrong.\n",
        mib);
    return !good;
}

/* ---- shared state for the mutex and condition cases ---- */
struct shared {
    pthread_mutex_t robust, plain;
    pthread_cond_t changed;
    volatile uint32_t stage, value;
};

static struct shared *make_shared(void)
{
    struct shared *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED) { return NULL; }
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&s->plain, &ma);
    pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&s->robust, &ma);
    pthread_condattr_init(&ca);
    pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    pthread_cond_init(&s->changed, &ca);
    return s;
}

static void objects(void)
{
    int fd = shm_open("/shmchk", O_CREAT | O_EXCL | O_RDWR, 0600);
    struct stat st = {0};
    bool sized = fd >= 0 && !ftruncate(fd, 3 * 4096) && !fstat(fd, &st) && st.st_size == 3 * 4096;
    check(sized, "a named object is created and sized, and fstat reports the size");
    errno = 0;
    check(
        shm_open("/shmchk", O_CREAT | O_EXCL | O_RDWR, 0600) < 0 && errno == EEXIST, "O_EXCL refuses an existing name");
    errno = 0;
    bool bad = shm_open("noslash", O_CREAT | O_RDWR, 0600) < 0 && errno == EINVAL;
    errno = 0;
    bad = bad && shm_open("/a/b", O_CREAT | O_RDWR, 0600) < 0 && errno == EINVAL;
    check(bad, "names without a leading slash or with another slash are refused");
    unsigned char *a = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int again = shm_open("/shmchk", O_RDWR, 0);
    unsigned char *b = again >= 0 ? mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, again, 0) : MAP_FAILED;
    bool zero = a != MAP_FAILED && a[0] == 0 && a[3 * 4096 - 1] == 0;
    if (a != MAP_FAILED) { memcpy(a + 4096, "shared page", 12); }
    check(
        zero && b != MAP_FAILED && !memcmp(b + 4096, "shared page", 12),
        "two mappings of one object see the same zero-filled pages");
    errno = 0;
    check(ftruncate(fd, 4096) < 0 && errno == EBUSY, "shrinking a mapped object is refused with EBUSY");
    unsigned char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
    bool copied = p != MAP_FAILED && !memcmp(p, "shared page", 12);
    if (copied) { p[0] = 'S'; }
    check(copied && a[4096] == 's' && p[0] == 'S', "a private mapping copies on write and leaves the object alone");
    int ro = shm_open("/shmchk", O_RDONLY, 0);
    errno = 0;
    bool readonly = ro >= 0 && mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED &&
        errno == EACCES && mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0) != MAP_FAILED;
    errno = 0;
    readonly = readonly && ftruncate(ro, 8192) < 0 && errno == EACCES;
    check(readonly, "a read-only descriptor maps for reading only and cannot resize");
    errno = 0;
    bool unlinked = !shm_unlink("/shmchk") && shm_open("/shmchk", O_RDWR, 0) < 0 && errno == ENOENT;
    check(unlinked && !memcmp(b + 4096, "shared page", 12), "an unlinked name is gone while its mappings live on");
    pid_t child = fork();
    if (!child) {
        unsigned char *wide = mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (wide == MAP_FAILED) { _exit(3); }
        wide[3 * 4096] = 1;
        _exit(0);
    }
    int status = reap(child);
    check(WIFSIGNALED(status), "touching a mapping past the object's size stops the process");
    munmap(a, 3 * 4096);
    munmap(b, 3 * 4096);
    munmap(p, 4096);
    close(fd);
    close(again);
    close(ro);
}

static void unnamed(void)
{
    int fd = memfd_create("shmchk", MFD_CLOEXEC);
    unsigned char *m =
        fd >= 0 && !ftruncate(fd, 8192) ? mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    pid_t child = m != MAP_FAILED ? fork() : -1;
    if (!child) {
        memcpy(m + 4100, "from the child", 15);
        _exit(0);
    }
    int status = reap(child);
    check(
        WIFEXITED(status) && !memcmp(m + 4100, "from the child", 15),
        "a memfd object mapped before fork is shared with the child");
    unsigned *anon = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    child = anon != MAP_FAILED ? fork() : -1;
    if (!child) {
        anon[10] = 0x5eed;
        _exit(0);
    }
    status = reap(child);
    check(WIFEXITED(status) && anon[10] == 0x5eed, "MAP_SHARED | MAP_ANONYMOUS memory is shared with a child");
    munmap(m, 8192);
    munmap(anon, 4096);
    close(fd);
}

static void condition(struct shared *s)
{
    pid_t child = fork();
    if (!child) {
        usleep(100000);
        pthread_mutex_lock(&s->plain);
        s->value = 42;
        pthread_cond_signal(&s->changed);
        pthread_mutex_unlock(&s->plain);
        _exit(0);
    }
    int64_t start = ms();
    pthread_mutex_lock(&s->plain);
    int waited = 0;
    while (s->value != 42 && !waited && ms() - start < 5000) {
        struct timespec at;
        clock_gettime(CLOCK_REALTIME, &at);
        at.tv_sec += 5;
        waited = pthread_cond_timedwait(&s->changed, &s->plain, &at);
    }
    pthread_mutex_unlock(&s->plain);
    int status = reap(child);
    check(
        s->value == 42 && !waited && WIFEXITED(status),
        "a process-shared condition variable wakes a waiter in another process");
}

static void robust(struct shared *s)
{
    /* The owner exits while this process waits. */
    s->stage = 0;
    pid_t child = fork();
    if (!child) {
        if (pthread_mutex_lock(&s->robust)) { _exit(2); }
        s->value = 1; /* half-done work */
        __atomic_store_n(&s->stage, 1, __ATOMIC_SEQ_CST);
        usleep(300000);
        _exit(0); /* without unlocking */
    }
    while (!__atomic_load_n(&s->stage, __ATOMIC_SEQ_CST)) { usleep(5000); }
    int got = pthread_mutex_lock(&s->robust);
    check(got == EOWNERDEAD && s->value == 1, "a waiter gets EOWNERDEAD when the owning process dies");
    check(
        !pthread_mutex_consistent(&s->robust) && !pthread_mutex_unlock(&s->robust) && !pthread_mutex_lock(&s->robust) &&
            !pthread_mutex_unlock(&s->robust),
        "after pthread_mutex_consistent it locks and unlocks normally");
    (void)reap(child);
    /* The owner exits with nobody waiting. */
    child = fork();
    if (!child) {
        if (pthread_mutex_lock(&s->robust)) { _exit(2); }
        _exit(0);
    }
    int status = reap(child);
    got = pthread_mutex_lock(&s->robust);
    check(
        WIFEXITED(status) && !WEXITSTATUS(status) && got == EOWNERDEAD,
        "with nobody waiting, the next locker still gets EOWNERDEAD");
    errno = 0;
    check(
        !pthread_mutex_unlock(&s->robust) && pthread_mutex_lock(&s->robust) == ENOTRECOVERABLE,
        "unlocking without pthread_mutex_consistent leaves it ENOTRECOVERABLE");
    errno = 0;
    check(
        pthread_mutex_trylock(&s->plain) == 0 && pthread_mutex_trylock(&s->plain) == EBUSY &&
            !pthread_mutex_unlock(&s->plain),
        "a process-shared mutex try-locks once");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "ring")) { return ring(argc >= 3 ? (unsigned)atoi(argv[2]) : 1024); }
    objects();
    unnamed();
    struct shared *s = make_shared();
    check(s != NULL, "process-shared mutexes and a condition variable are initialized in shared memory");
    if (s) {
        condition(s);
        robust(s);
    }
    printf(
        failures ? "FAIL: shmchk %u of %u cases failed.\n" : "PASS: shmchk %u shared memory cases.\n",
        failures ? failures : cases, cases);
    return failures != 0;
}
