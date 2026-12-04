#ifndef OUROS_SIGNAL_H
#define OUROS_SIGNAL_H
#include <sys/types.h>
typedef int sig_atomic_t;
typedef uint64_t sigset_t;
struct sigaction { void (*sa_handler)(int);sigset_t sa_mask;int sa_flags; };
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIGINT 2
#define SIGUSR1 10
#define SIGALRM 14
#define SIGTERM 15
#define SIGWINCH 28
int sigemptyset(sigset_t *);
int sigaddset(sigset_t *,int);
int sigaction(int,const struct sigaction *,struct sigaction *);
int kill(pid_t,int);
int raise(int);
#endif
