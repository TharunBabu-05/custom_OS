#ifndef OUROS_SYS_SELECT_H
#define OUROS_SYS_SELECT_H
#include <signal.h>
#include <time.h>
#include "user_abi.h"

#define FD_SETSIZE UOS_NUMBERED_FD_MAX
typedef struct {
    uint64_t bits[(FD_SETSIZE + 63) / 64];
} fd_set;
struct timeval {
    time_t tv_sec;
    long tv_usec;
};
static inline void FD_ZERO(fd_set *set) { *set = (fd_set){0}; }
static inline void FD_SET(int fd, fd_set *set) { set->bits[fd / 64] |= UINT64_C(1) << (fd % 64); }
static inline void FD_CLR(int fd, fd_set *set) { set->bits[fd / 64] &= ~(UINT64_C(1) << (fd % 64)); }
static inline int FD_ISSET(int fd, const fd_set *set) { return (int)((set->bits[fd / 64] >> (fd % 64)) & 1); }
int select(int, fd_set *, fd_set *, fd_set *, struct timeval *);
#endif
