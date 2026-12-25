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
struct sigaction {
    void (*sa_handler)(int);
    sigset_t sa_mask;
    int sa_flags;
};
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#define SA_ONSTACK 1
#define SA_NODEFER 2
#define SA_RESTART 4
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
int sigemptyset(sigset_t *);
int sigaddset(sigset_t *, int);
int sigprocmask(int, const sigset_t *, sigset_t *);
int sigsuspend(const sigset_t *);
int sigaltstack(const stack_t *, stack_t *);
int sigaction(int, const struct sigaction *, struct sigaction *);
int kill(pid_t, int);
int raise(int);
#endif
