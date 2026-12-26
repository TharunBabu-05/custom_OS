/* sigchk: conformance cases for richer signals (task 576): SA_SIGINFO and
 * siginfo_t, queued real-time signals through sigqueue, taking a pending
 * signal without a handler, and signals as an event-set source. Prints one
 * line per case and a PASS line when all 40 pass. */
#include "user.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned cases, failures;
static void check(bool good, const char *what)
{
    ++cases;
    if (!good) { ++failures; }
    printf("%s %02u %s\n", good ? "ok" : "FAIL", cases, what);
}

static volatile int hits, last_signo, last_code, last_value, order[64], orders;
static volatile pid_t last_pid;
static volatile uid_t last_uid;
static volatile uintptr_t last_addr, last_context, last_stack;
static void info_handler(int signal, siginfo_t *info, void *context)
{
    ++hits;
    last_signo = info ? info->si_signo : -1;
    last_code = info ? info->si_code : -1;
    last_pid = info ? info->si_pid : -1;
    last_uid = info ? info->si_uid : 0;
    last_value = info ? info->si_value.sival_int : -1;
    last_addr = info ? (uintptr_t)info->si_addr : 0;
    last_context = (uintptr_t)context;
    unsigned char probe;
    last_stack = (uintptr_t)&probe;
    if (orders < 64) { order[orders++] = signal * 1000 + last_value; }
}
static volatile int plain_hits, plain_signal;
static void plain_handler(int signal)
{
    ++plain_hits;
    plain_signal = signal;
}

static unsigned char *segv_page;
static void segv_handler(int signal, siginfo_t *info, void *context)
{
    info_handler(signal, info, context);
    (void)mprotect(segv_page, 4096, PROT_READ | PROT_WRITE);
}

/* The outer handler queues a real-time signal that interrupts it. */
static volatile int nested_inner, outer_value_after;
static void inner_handler(int signal, siginfo_t *info, void *context)
{
    (void)signal;
    (void)context;
    nested_inner = info->si_value.sival_int;
}
static void outer_handler(int signal, siginfo_t *info, void *context)
{
    (void)signal;
    (void)context;
    int before = info->si_value.sival_int;
    (void)sigqueue(getpid(), SIGRTMIN + 5, (union sigval){.sival_int = 55});
    outer_value_after = info->si_value.sival_int == before ? before : -1;
}

static int install(int signal, void (*handler)(int, siginfo_t *, void *), int flags)
{
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | flags};
    return sigaction(signal, &action, NULL);
}
static int block(int signal, int how)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    return sigprocmask(how, &set, NULL);
}
static int queue(int signal, int value) { return sigqueue(getpid(), signal, (union sigval){.sival_int = value}); }
static void reset(void)
{
    hits = orders = 0;
    last_signo = last_code = last_value = -1;
}
static int64_t eset(unsigned op, uint64_t id, uint64_t address, uint64_t capacity, uint64_t ms)
{ return uos_call(UOS_SYS_EVENT_WAIT, op, id, address, UOS_EVENT_SET, capacity, ms); }

int main(void)
{
    pid_t self = getpid();
    /* SA_SIGINFO and siginfo_t. */
    check(!install(SIGUSR1, info_handler, 0), "sigaction accepts SA_SIGINFO");
    reset();
    check(!raise(SIGUSR1) && hits == 1, "raise runs the SA_SIGINFO handler once");
    check(last_signo == SIGUSR1, "si_signo names the signal");
    check(last_code == SI_USER, "kill and raise give SI_USER");
    check(last_pid == self, "si_pid is the sender");
    check(last_uid == getuid(), "si_uid is the sender's user");
    reset();
    check(!queue(SIGUSR1, 42) && last_code == SI_QUEUE, "sigqueue gives SI_QUEUE");
    check(last_value == 42, "si_value carries the queued value");
    check(last_context == 0, "the third handler argument is null");
    struct sigaction plain = {.sa_handler = plain_handler};
    check(
        !sigaction(SIGUSR1, &plain, NULL) && !raise(SIGUSR1) && plain_hits == 1 && plain_signal == SIGUSR1,
        "a handler without SA_SIGINFO still gets the signal number");

    /* SIGSEGV with a fault address. */
    segv_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    reset();
    bool mapped =
        segv_page != MAP_FAILED && !mprotect(segv_page, 4096, PROT_READ) && !install(SIGSEGV, segv_handler, 0);
    volatile unsigned char *target = segv_page + 77;
    if (mapped) { *target = 0x5a; }
    check(mapped && last_addr == (uintptr_t)target, "SIGSEGV si_addr is the faulting address");
    check(last_code == SEGV_MAPERR && last_signo == SIGSEGV, "SIGSEGV has a fault code");
    check(mapped && *target == 0x5a, "returning from the handler retries the store");

    /* Queued real-time signals. */
    check(SIGRTMIN == 21 && SIGRTMAX == 27 && !install(SIGRTMIN, info_handler, 0), "real-time signals take handlers");
    reset();
    check(
        !block(SIGRTMIN, SIG_BLOCK) && !queue(SIGRTMIN, 1) && !queue(SIGRTMIN, 2) && !queue(SIGRTMIN, 3) && hits == 0,
        "blocked real-time signals queue");
    check(!block(SIGRTMIN, SIG_UNBLOCK) && hits == 3, "unblocking delivers every queued instance");
    check(
        orders == 3 && order[0] == SIGRTMIN * 1000 + 1 && order[1] == SIGRTMIN * 1000 + 2 &&
            order[2] == SIGRTMIN * 1000 + 3,
        "one signal's instances arrive in the order sent");
    reset();
    sigset_t both;
    sigemptyset(&both);
    sigaddset(&both, SIGRTMIN);
    sigaddset(&both, SIGRTMIN + 1);
    bool queued = !install(SIGRTMIN + 1, info_handler, 0) && !sigprocmask(SIG_BLOCK, &both, NULL) &&
        !queue(SIGRTMIN + 1, 9) && !queue(SIGRTMIN, 8) && !sigprocmask(SIG_UNBLOCK, &both, NULL);
    check(queued && orders == 2 && order[0] == SIGRTMIN * 1000 + 8, "the lower real-time signal comes first");
    check(orders == 2 && order[1] == (SIGRTMIN + 1) * 1000 + 9, "then the higher one");
    reset();
    check(
        !install(SIGUSR1, info_handler, 0) && !block(SIGUSR1, SIG_BLOCK) && !raise(SIGUSR1) && !raise(SIGUSR1) &&
            !block(SIGUSR1, SIG_UNBLOCK) && hits == 1,
        "a standard signal does not queue");
    reset();
    int sent = 0;
    bool limit = !install(SIGRTMIN + 2, info_handler, 0) && !block(SIGRTMIN + 2, SIG_BLOCK);
    while (limit && sent < UOS_SIGQUEUE_MAX && !queue(SIGRTMIN + 2, sent)) { ++sent; }
    errno = 0;
    int over = queue(SIGRTMIN + 2, 99);
    check(sent == UOS_SIGQUEUE_MAX && over == -1, "the queue holds 32 signals");
    check(errno == EAGAIN, "a full queue fails with EAGAIN");
    check(!block(SIGRTMIN + 2, SIG_UNBLOCK) && hits == UOS_SIGQUEUE_MAX, "all 32 are delivered");
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    check(
        !sigaction(SIGRTMIN + 3, &ignore, NULL) && !queue(SIGRTMIN + 3, 1) &&
            uos_signal_take(1u << (SIGRTMIN + 3), NULL) == UOS_EAGAIN,
        "an ignored real-time signal is discarded");
    bool dropped = !install(SIGRTMIN + 3, info_handler, 0) && !block(SIGRTMIN + 3, SIG_BLOCK) &&
        !queue(SIGRTMIN + 3, 1) && !queue(SIGRTMIN + 3, 2) && !sigaction(SIGRTMIN + 3, &ignore, NULL);
    check(
        dropped && uos_signal_take(1u << (SIGRTMIN + 3), NULL) == UOS_EAGAIN,
        "ignoring a signal drops its queued instances");
    pid_t child = fork();
    if (!child) {
        (void)queue(SIGRTMIN + 4, 1);
        _exit(9);
    }
    int status = 0;
    check(
        child > 0 && waitpid(child, &status, 0) == child && !WIFEXITED(status) && WTERMSIG(status) == SIGRTMIN + 4,
        "a real-time signal ends the process by default");
    reset();
    check(
        !install(SIGRTMIN + 1, info_handler, 0) && !kill(self, SIGRTMIN + 1) && hits == 1 && last_code == SI_USER,
        "kill sends a real-time signal as SI_USER");

    /* Taking a pending signal without a handler. */
    struct uos_siginfo taken = {0};
    bool parked = !block(SIGRTMIN + 6, SIG_BLOCK) && !queue(SIGRTMIN + 6, 7);
    check(parked && uos_signal_take(1u << (SIGRTMIN + 6), &taken) == SIGRTMIN + 6, "take returns a blocked signal");
    check(taken.code == UOS_SI_QUEUE && taken.value == 7 && taken.pid == (uint64_t)self, "take fills the siginfo");
    check(uos_signal_take(1u << (SIGRTMIN + 6), &taken) == UOS_EAGAIN, "take on nothing pending is EAGAIN");
    check(
        !queue(SIGRTMIN + 6, 8) &&
            uos_signal_take(1u << (SIGRTMIN + 6), (struct uos_siginfo *)(uintptr_t)8) == UOS_EFAULT,
        "take refuses a bad siginfo address");
    (void)uos_signal_take(1u << (SIGRTMIN + 6), NULL);

    /* Signals as an event-set source. */
    int64_t set = eset(UOS_ESET_CREATE, 0, 0, 0, 0);
    struct uos_event_set_ctl ctl = {
        UOS_ESET_ADD, 0, 576, {.object = 1u << (SIGRTMIN + 6), .source = UOS_EVENT_SIGNAL, .events = UOS_EVENT_READ}};
    check(set >= 0 && !eset(UOS_ESET_CTL, (uint64_t)set, (uintptr_t)&ctl, 0, 0), "an event set watches a signal mask");
    struct uos_event_ready out[4];
    check(eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 4, 0) == 0, "nothing pending reports nothing");
    check(
        !queue(SIGRTMIN + 6, 3) && eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 4, 100) == 1 &&
            out[0].cookie == 576 && (out[0].revents & UOS_EVENT_READ),
        "a blocked pending signal makes the set ready");
    check(
        uos_signal_take(1u << (SIGRTMIN + 6), &taken) == SIGRTMIN + 6 && taken.value == 3 &&
            eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 4, 0) == 0,
        "taking it clears the readiness");
    struct uos_event_set_ctl wide = {
        UOS_ESET_ADD, 0, 1, {.object = 1ULL << 40, .source = UOS_EVENT_SIGNAL, .events = UOS_EVENT_READ}};
    check(eset(UOS_ESET_CTL, (uint64_t)set, (uintptr_t)&wide, 0, 0) < 0, "a mask past the signal range is refused");
    (void)eset(UOS_ESET_CLOSE, (uint64_t)set, 0, 0, 0);

    /* Flags, alternate stacks, nesting and masks. */
    struct sigaction bad = {.sa_sigaction = info_handler, .sa_flags = SA_SIGINFO | 0x100};
    check(sigaction(SIGUSR1, &bad, NULL) == -1, "unknown flags are refused");
    static unsigned char alternate[SIGSTKSZ] __attribute__((aligned(16)));
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    reset();
    bool on_stack = !sigaltstack(&stack, NULL) && !install(SIGUSR1, info_handler, SA_ONSTACK) && !queue(SIGUSR1, 5);
    check(
        on_stack && last_stack >= (uintptr_t)alternate && last_stack < (uintptr_t)alternate + sizeof(alternate) &&
            last_value == 5,
        "SA_SIGINFO works on the alternate stack");
    check(
        !install(SIGRTMIN + 5, inner_handler, 0) && !install(SIGALRM, outer_handler, 0) && !queue(SIGALRM, 4) &&
            nested_inner == 55 && outer_value_after == 4,
        "a nested handler leaves the outer siginfo intact");
    sigset_t now;
    check(
        !block(SIGRTMAX, SIG_BLOCK) && !sigprocmask(SIG_SETMASK, NULL, &now) && (now & (1ULL << SIGRTMAX)),
        "sigprocmask blocks real-time signals");
    (void)block(SIGRTMAX, SIG_UNBLOCK);
    if (failures) {
        printf("FAIL: sigchk %u of %u cases failed\n", failures, cases);
        return 1;
    }
    printf(
        "PASS: sigchk %u signal conformance cases: SA_SIGINFO, queued real-time signals, take and event sets.\n",
        cases);
    return 0;
}
