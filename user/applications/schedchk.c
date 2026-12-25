#include "user.h"
#include "uos_mutex.h"

static const char app[] = "/boot/SCHEDCHK.ELF";

static void number(uint64_t value)
{
    char text[21];
    unsigned at = sizeof(text) - 1;
    text[at] = 0;
    do {
        text[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    uos_puts(text + at);
}

static int failed(unsigned line)
{
    uos_puts("FAIL: SCHEDCHK line ");
    number(line);
    uos_puts("\n");
    return 1;
}
#define CHECK(condition) \
    do { \
        if (!(condition)) { return failed(__LINE__); } \
    } while (0)

static void word(struct app_args *args, const char *text)
{
    args->offset[args->count++] = args->used;
    do {
        args->bytes[args->used++] = *text;
    } while (*text++);
}

static int64_t spawn(const char *path, const char *mode)
{
    struct app_args args = {0};
    word(&args, path);
    if (mode) { word(&args, mode); }
    return uos_spawn(&args, 8);
}

static int compare(uint64_t low, uint64_t high)
{
    struct uos_sched_info start_low, start_high, end_low, end_high;
    CHECK(!uos_sched_get(low, &start_low) && start_low.quantum_ticks == UOS_SCHED_LOW);
    CHECK(!uos_sched_get(high, &start_high) && start_high.quantum_ticks == UOS_SCHED_HIGH);
    CHECK(!uos_sleep_ms(700) && !uos_sleep_ms(700));
    CHECK(!uos_sched_get(low, &end_low) && !uos_sched_get(high, &end_high));
    uint64_t low_ticks = end_low.user_ticks - start_low.user_ticks;
    uint64_t high_ticks = end_high.user_ticks - start_high.user_ticks;
    uos_puts("User ticks low=");
    number(low_ticks);
    uos_puts(" high=");
    number(high_ticks);
    uos_puts("\n");
    CHECK(low_ticks >= 8 && high_ticks >= 3 * low_ticks && high_ticks <= 5 * low_ticks);
    CHECK(
        end_low.ready_ticks - start_low.ready_ticks >= 2 * low_ticks && end_high.ready_ticks > start_high.ready_ticks);
    return 0;
}

/* Fair class (task 542): three CPU-bound children with weights 1, 2 and 4
 * share one CPU for 10 s. Each share must be within 5 % of weight / 7. */
static int fair_shares(void)
{
    static const unsigned weights[3] = {UOS_SCHED_LOW, UOS_SCHED_NORMAL, UOS_SCHED_HIGH};
    uint64_t pid[3], ticks[3], total = 0;
    struct uos_sched_info start[3], end[3];
    for (unsigned i = 0; i < 3; ++i) {
        struct app_args args = {0};
        word(&args, "/boot/SPIN.ELF");
        /* Plain spawn allows two children; the extended call allows UOS_JOB_MAX. */
        int64_t child = uos_spawn_ex(&args, 30, 0, 0);
        CHECK(child > 0);
        pid[i] = (uint64_t)child;
    }
    /* A spawned child accepts scheduling changes once its image is loaded. */
    CHECK(!uos_sleep_ms(100));
    for (unsigned i = 0; i < 3; ++i) { CHECK(!uos_sched_set(pid[i], weights[i])); }
    CHECK(!uos_sleep_ms(200));
    for (unsigned i = 0; i < 3; ++i) { CHECK(!uos_sched_get(pid[i], &start[i])); }
    for (unsigned second = 0; second < 10; ++second) { CHECK(!uos_sleep_ms(1000)); }
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(!uos_sched_get(pid[i], &end[i]));
        ticks[i] = end[i].user_ticks - start[i].user_ticks;
        total += ticks[i];
    }
    uos_puts("Fair shares permille low=");
    number(ticks[0] * 1000 / (total ? total : 1));
    uos_puts(" normal=");
    number(ticks[1] * 1000 / (total ? total : 1));
    uos_puts(" high=");
    number(ticks[2] * 1000 / (total ? total : 1));
    uos_puts(" expected=142/285/571 ticks=");
    number(total);
    uos_puts("\n");
    CHECK(total >= 500);
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t expected = total * weights[i], measured = ticks[i] * 7;
        uint64_t error = measured > expected ? measured - expected : expected - measured;
        CHECK(error * 20 <= expected);
    }
    for (unsigned i = 0; i < 3; ++i) { CHECK(!uos_child_cancel(pid[i]) && uos_wait(pid[i]) == 130); }
    uos_puts("PASS: fair class shares one CPU by weight within 5 % over 10 s.\n");
    return 0;
}

/* Burn 1.2 s of CPU, then exit. */
static int burn(void)
{
    int64_t start = uos_time_us();
    while (uos_time_us() - start < 1200000) { __asm__ volatile("" ::: "memory"); }
    return 0;
}

/* A real-time child runs before every fair task: on one CPU a fair spinner
 * gets almost no time while it runs. */
static int realtime_class(void)
{
    int64_t fair = spawn("/boot/SPIN.ELF", 0);
    CHECK(fair > 0 && !uos_sleep_ms(100));
    int64_t rt = spawn(app, "burn");
    CHECK(rt > 0 && !uos_sleep_ms(20));
    CHECK(uos_sched_control(UOS_SCHED_REALTIME, (uint64_t)rt, UOS_SCHED_RT_MAX + 1) == UOS_ERROR);
    CHECK(!uos_sched_control(UOS_SCHED_REALTIME, (uint64_t)rt, 10));
    struct uos_sched_info before, after;
    CHECK(!uos_sched_get((uint64_t)fair, &before));
    int64_t waited = uos_time_us();
    CHECK(!uos_wait((uint64_t)rt));
    waited = uos_time_us() - waited;
    CHECK(!uos_sched_get((uint64_t)fair, &after));
    uos_puts("Real-time burn waited_ms=");
    number((uint64_t)waited / 1000);
    uos_puts(" fair_ticks_meanwhile=");
    number(after.user_ticks - before.user_ticks);
    uos_puts("\n");
    CHECK(waited >= 1000000 && after.user_ticks - before.user_ticks <= 5);
    CHECK(!uos_child_cancel((uint64_t)fair) && uos_wait((uint64_t)fair) == 130);
    uos_puts("PASS: real-time class runs before the fair class.\n");
    return 0;
}

/* Real-time priority inheritance (task 546), seeded on one CPU: the main
 * thread (fair) holds a PI mutex, an RT 20 thread blocks on it, then an
 * RT 10 thread spins for 300 ms. The holder must inherit RT 20, finish its
 * 20 ms of work before the spinner runs, and hand over the lock: the RT 20
 * waiter must not wait behind the medium-priority spin. */
struct pi_test {
    struct uos_pi_mutex lock;
    uint32_t waiting;
    int64_t blocked_at, acquired_at;
};
static struct pi_test pi_state;

static int pi_high(void *argument)
{
    struct pi_test *t = argument;
    t->blocked_at = uos_time_us();
    __atomic_store_n(&t->waiting, 1, __ATOMIC_RELEASE);
    if (uos_pi_mutex_lock(&t->lock, 3000)) { return 1; }
    t->acquired_at = uos_time_us();
    return uos_pi_mutex_unlock(&t->lock) ? 1 : 0;
}

static int pi_medium(void *argument)
{
    (void)argument;
    int64_t start = uos_time_us();
    while (uos_time_us() - start < 300000) { __asm__ volatile("" ::: "memory"); }
    return 0;
}

static int priority_inversion(void)
{
    struct pi_test *t = &pi_state;
    CHECK(!uos_pi_mutex_lock(&t->lock, 500));
    int64_t high = uos_thread_create(pi_high, t, 0);
    CHECK(high > 0 && !uos_sched_control(UOS_SCHED_REALTIME, (uint64_t)high, 20));
    int64_t until = uos_time_us() + 500000;
    while (!__atomic_load_n(&t->waiting, __ATOMIC_ACQUIRE) && uos_time_us() < until) { (void)uos_yield(); }
    CHECK(t->waiting);
    for (unsigned i = 0; i < 4; ++i) { (void)uos_yield(); } /* the waiter reaches the lock */
    int64_t medium = uos_thread_create(pi_medium, NULL, 0);
    CHECK(medium > 0 && !uos_sched_control(UOS_SCHED_REALTIME, (uint64_t)medium, 10));
    int64_t start = uos_time_us();
    while (uos_time_us() - start < 20000) { __asm__ volatile("" ::: "memory"); }
    CHECK(!uos_pi_mutex_unlock(&t->lock));
    CHECK(!uos_thread_join((uint64_t)high) && !uos_thread_join((uint64_t)medium));
    int64_t waited = t->acquired_at - t->blocked_at;
    uos_puts("PI inversion waiter_blocked_us=");
    number((uint64_t)waited);
    uos_puts("\n");
    CHECK(t->acquired_at && waited < 150000);
    uos_puts("PASS: real-time priority inheritance kept a medium-priority spinner from delaying the waiter.\n");
    return 0;
}

static int inherited(void)
{
    CHECK(uos_signal_wait(3000) == UOS_SIGUSR1);
    struct uos_sched_info info;
    do {
        CHECK(!uos_sched_get(0, &info) && info.quantum_ticks == UOS_SCHED_HIGH);
    } while (info.user_ticks < 8);
    int64_t pid = spawn(app, "descendant");
    CHECK(pid > 0 && !uos_wait((uint64_t)pid));
    struct app_args next = {0};
    word(&next, app);
    word(&next, "exec");
    (void)uos_exec(&next);
    return failed(__LINE__);
}

int app_main(void)
{
    struct uos_sched_info info;
    CHECK(!uos_sched_get(0, &info) && info.pid == (uint64_t)uos_getpid() && !info.reserved);
    if (uos_argc() == 2) {
        char mode[16];
        CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
        if (mode[0] == 'i') { return inherited(); }
        if (mode[0] == 'f') { return fair_shares(); }
        if (mode[0] == 'r') { return realtime_class(); }
        if (mode[0] == 'b') { return burn(); }
        if (mode[0] == 'p') { return priority_inversion(); }
        CHECK(info.quantum_ticks == UOS_SCHED_HIGH);
        if (mode[0] == 'd') { return 0; }
        CHECK(mode[0] == 'e' && info.user_ticks >= 8);
        return 0;
    }
    CHECK(uos_argc() == 1 && info.quantum_ticks == UOS_SCHED_NORMAL);
    CHECK(
        uos_sched_get(0, 0) == UOS_EFAULT && uos_sched_get(info.pid, &info) == UOS_ECHILD &&
        uos_sched_set(info.pid, UOS_SCHED_HIGH) == UOS_ECHILD);
    int64_t first = spawn("/boot/SPIN.ELF", 0);
    int64_t second = spawn("/boot/SPIN.ELF", 0);
    CHECK(first > 0 && second > first);
    uint64_t a = (uint64_t)first, b = (uint64_t)second;
    CHECK(uos_call2(UOS_SYS_SCHED_SET, a, (1ULL << 32) | UOS_SCHED_HIGH) == UOS_ERROR);
    CHECK(!uos_sched_get(a, &info) && info.quantum_ticks == UOS_SCHED_NORMAL && info.pid == a);
    CHECK(!uos_sched_set(a, UOS_SCHED_LOW) && !uos_sched_set(b, UOS_SCHED_HIGH) && !compare(a, b));
    CHECK(!uos_sched_set(a, UOS_SCHED_HIGH) && !uos_sched_set(b, UOS_SCHED_LOW) && !compare(b, a));
    CHECK(!uos_child_cancel(a) && !uos_child_cancel(b));
    CHECK(
        !uos_sched_get(a, &info) && info.quantum_ticks == UOS_SCHED_HIGH && info.user_ticks &&
        uos_sched_set(a, UOS_SCHED_NORMAL) == UOS_ECHILD);
    CHECK(uos_wait(a) == 130 && uos_wait(b) == 130 && uos_sched_get(a, &info) == UOS_ECHILD);

    int64_t child = spawn(app, "inherit");
    CHECK(
        child > 0 && !uos_sched_set((uint64_t)child, UOS_SCHED_HIGH) &&
        !uos_signal_send((uint64_t)child, UOS_SIGUSR1) && !uos_wait((uint64_t)child));
    uos_puts("PASS: weighted EL0 scheduling, bounded progress, priority ownership, inheritance and exec accounting.\n");
    return 0;
}
