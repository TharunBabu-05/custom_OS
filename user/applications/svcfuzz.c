#include "user.h"
#include "libc.h"

enum { ROUNDS = 24, PAGE = 4096 };
static const uint64_t invalid = UINT64_C(0xffffffffffffffe1);

static uint32_t random_word(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static int failure(unsigned call, unsigned round)
{
    printf("FAIL: SVCFUZZ syscall=%u round=%u\n", call, round);
    return 1;
}

static int run_cases(void *argument)
{
    uint32_t seed = *(const uint32_t *)argument;
    int64_t allocation = uos_alloc_pages(1);
    if (allocation < 0) { return failure(UOS_SYS_ALLOC_PAGES, 0); }
    uintptr_t page = (uintptr_t)allocation;
    for (unsigned call = 1; call <= UOS_SYS_LAST; ++call) {
        for (unsigned round = 0; round < ROUNDS; ++round) {
            uintptr_t bad[] = {0, 1, invalid, page + PAGE - 1};
            uint64_t address = bad[random_word(&seed) % 4];
            uint64_t a = invalid, b = invalid, c = invalid, d = invalid;
            switch (call) {
                case UOS_SYS_RANDOM:
                case UOS_SYS_WRITE:
                    a = address;
                    b = 16;
                    break;
                case UOS_SYS_READLINE:
                case UOS_SYS_READLINE_EDIT:
                    a = invalid;
                    b = 16;
                    break;
                case UOS_SYS_GETCWD:
                    a = address;
                    b = 16;
                    break;
                case UOS_SYS_STAT:
                case UOS_SYS_FILEHASH:
                case UOS_SYS_STATFS:
                    a = address;
                    b = 16;
                    c = address;
                    break;
                case UOS_SYS_READDIR:
                    a = address;
                    b = 16;
                    c = 0;
                    d = address;
                    break;
                case UOS_SYS_COPY:
                case UOS_SYS_RENAME:
                case UOS_SYS_PUBLISH:
                    a = address;
                    b = 16;
                    c = address;
                    d = 16;
                    break;
                case UOS_SYS_SIGNAL_WAIT: a = 1; break;
                case UOS_SYS_IPC_RECV:
                case UOS_SYS_CHANNEL_SEND:
                case UOS_SYS_CHANNEL_RECV:
                    b = address;
                    c = 0;
                    break;
                case UOS_SYS_IPC_SEND:
                    a = address;
                    b = 0;
                    break;
                case UOS_SYS_FUTEX_WAIT:
                    a = page + 1;
                    b = 0;
                    c = 1;
                    break;
                case UOS_SYS_FUTEX_WAKE:
                    a = page + 1;
                    b = 1;
                    break;
                case UOS_SYS_POLICY_RESTRICT: a = UOS_POLICY_ALL + 1; break;
                default:
                    /* Unknown handles/selectors and non-user addresses only. */
                    b -= random_word(&seed) & 7;
                    break;
            }
            int64_t rc = uos_call(call, a, b, c, d, invalid, invalid);
            switch (call) {
                case UOS_SYS_FORK:
                case UOS_SYS_GETCWD:
                case UOS_SYS_RANDOM:
                case UOS_SYS_WRITE:
                case UOS_SYS_FUTEX_WAIT:
                case UOS_SYS_FUTEX_WAKE:
                    if (rc >= 0) { return failure(call, round); }
                    break;
                default: break;
            }
        }
    }
    return uos_free_pages((void *)page) ? failure(UOS_SYS_FREE_PAGES, 0) : 0;
}

struct shared_word {
    uint32_t ready, start;
};

static int thread_cases(void *argument)
{
    struct shared_word *word = argument;
    __atomic_store_n(&word->ready, 1, __ATOMIC_RELEASE);
    (void)uos_futex_wake(&word->ready, 1);
    while (!__atomic_load_n(&word->start, __ATOMIC_ACQUIRE)) {
        int64_t status = uos_futex_wait(&word->start, 0, 1000);
        if (status && status != UOS_EAGAIN) { return 1; }
    }
    for (unsigned i = 0; i < ROUNDS; ++i) {
        if (uos_futex_wait(&word->start, 0, 1) != UOS_EAGAIN ||
            uos_call4(UOS_SYS_FUTEX_WAIT, (uintptr_t)&word->start + 1, 0, 1, 0) >= 0 ||
            uos_call4(UOS_SYS_EVENT_WAIT, invalid, 1, 0, 0) >= 0 || uos_yield()) {
            return 2;
        }
    }
    return 0;
}

static int filter_matrix(void)
{
    int64_t child = uos_fork();
    if (child < 0) { return failure(UOS_SYS_FORK, 0); }
    if (child) {
        int64_t code = uos_wait((uint64_t)child);
        if (code > 0 && code <= UOS_SYS_LAST + 2) { return failure((unsigned)code - 1, 0); }
        if (code) { return failure(UOS_SYS_WAIT, 0); }
        child = uos_fork();
        if (child < 0) { return failure(UOS_SYS_FORK, 0); }
        if (child) {
            int status = 0;
            return uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) != child ||
                    status != UOS_SIGSYS
                ? failure(UOS_SYS_EXIT, 0)
                : 0;
        }
        struct uos_syscall_filter kill = {0};
        kill.rule[UOS_SYS_EXIT] = UOS_FILTER_KILL;
        if (uos_filter_restrict(&kill)) { return failure(UOS_SYS_POLICY_RESTRICT, 0); }
        (void)uos_call2(UOS_SYS_EXIT, 0, 0);
        return failure(UOS_SYS_EXIT, 0);
    }

    struct uos_syscall_filter rules = {0};
    /* Exercise all published errno values through the policy dispatcher.
     * Leave EXIT available so the test child can always be collected. */
    for (unsigned call = 1; call <= UOS_SYS_LAST; ++call) {
        rules.rule[call] = (uint8_t)(1 + (call - 1) % (unsigned)(-UOS_ESTOPPED));
    }
    if (uos_filter_restrict(&rules)) { return failure(UOS_SYS_POLICY_RESTRICT, 0); }
    for (unsigned call = 1; call <= UOS_SYS_LAST; ++call) {
        if (uos_call(call, 0, 0, 0, 0, 0, 0) != -(int64_t)rules.rule[call]) {
            (void)uos_call2(UOS_SYS_EXIT, call + 1, 0);
            return 1;
        }
    }
    unsigned result = uos_call(UOS_SYS_LAST + 1, 0, 0, 0, 0, 0, 0) == UOS_ERROR ? 0 : UOS_SYS_LAST + 2;
    (void)uos_call2(UOS_SYS_EXIT, result, 0);
    return 1;
}

int app_main(void)
{
    if (filter_matrix()) { return 1; }
    const uint32_t seed = UINT32_C(0x85459731);
    struct shared_word word = {0};
    int64_t tid = uos_thread_create(thread_cases, &word, 0);
    if (tid < 0) { return failure(UOS_SYS_THREAD_CREATE, 0); }
    while (!__atomic_load_n(&word.ready, __ATOMIC_ACQUIRE)) {
        int64_t status = uos_futex_wait(&word.ready, 0, 1000);
        if (status && status != UOS_EAGAIN) { return failure(UOS_SYS_FUTEX_WAIT, 0); }
    }
    __atomic_store_n(&word.start, 1, __ATOMIC_RELEASE);
    if (uos_futex_wake(&word.start, 1) < 0 || uos_thread_join((uint64_t)tid)) {
        return failure(UOS_SYS_THREAD_JOIN, 0);
    }
    /* Fork is operand-free. Enter the denied path before the syscall sweep. */
    if (uos_policy_restrict(UOS_POLICY_ALL & ~UOS_ALLOW_SPAWN) || run_cases((void *)&seed)) { return 1; }
    printf("PASS: SVCFUZZ covered %u syscall IDs with seed %08x and thread cleanup.\n", UOS_SYS_LAST + 1, seed);
    return 0; /* The runtime exercises EXIT. */
}
