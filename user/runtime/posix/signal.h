#ifndef OUROS_SIGNAL_H
#define OUROS_SIGNAL_H
#include <sys/types.h>
typedef int sig_atomic_t;
typedef uint64_t sigset_t;
typedef struct {
    void *ss_sp;
    size_t ss_size;
    int ss_flags;
} stack_t;
union sigval {
    int sival_int;
    void *sival_ptr;
};
/* The layout of struct uos_siginfo (task 576). */
typedef struct {
    int si_signo, si_code;
    pid_t si_pid;
    uid_t si_uid;
    uint32_t si_reserved;
    void *si_addr;
    union sigval si_value;
} siginfo_t;
struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t *, void *);
    };
    sigset_t sa_mask;
    int sa_flags;
};
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#define SA_ONSTACK 1
#define SA_NODEFER 2
#define SA_RESTART 4
#define SA_SIGINFO 8
#define SI_USER 0
#define SI_QUEUE (-1)
#define SI_TIMER (-2)
#define SI_KERNEL 0x80
#define SEGV_MAPERR 1
#define SEGV_ACCERR 2
#define CLD_STOPPED 5
#define SS_DISABLE 1
#define SS_ONSTACK 2
#define MINSIGSTKSZ 4096
#define SIGSTKSZ 16384
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIGINT 2
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGTSTP 20
#define SIGWINCH 28
/* Task 574: background terminal reads. Not Linux's numbers: 21 and 22 are
 * real-time signals here. */
#define SIGTTIN 29
#define SIGTTOU 30
#define SIGRTMIN 21
#define SIGRTMAX 27
int sigemptyset(sigset_t *);
int sigaddset(sigset_t *, int);
int sigprocmask(int, const sigset_t *, sigset_t *);
int sigsuspend(const sigset_t *);
int sigaltstack(const stack_t *, stack_t *);
int sigaction(int, const struct sigaction *, struct sigaction *);
int kill(pid_t, int);
int raise(int);
int sigqueue(pid_t, int, union sigval);
#endif
