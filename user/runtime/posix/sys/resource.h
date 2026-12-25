#ifndef OUROS_SYS_RESOURCE_H
#define OUROS_SYS_RESOURCE_H
#include <sys/types.h>
/* Per-process resource limits over UOS_CGROUP_RLIMIT_* (task 551). OurOS
 * keeps one value per limit: rlim_cur and rlim_max read back equal, and a
 * set uses rlim_cur. RLIM_INFINITY is no limit. RLIMIT_CPU is in seconds
 * here and microseconds in the native call. */
typedef uint64_t rlim_t;
struct rlimit {
    rlim_t rlim_cur, rlim_max;
};
#define RLIM_INFINITY ((rlim_t) - 1)
#define RLIMIT_NOFILE 0
#define RLIMIT_AS 1
#define RLIMIT_CPU 2
#define RLIMIT_NPROC 3
#define RLIMIT_STACK 4
int getrlimit(int resource, struct rlimit *limit);
int setrlimit(int resource, const struct rlimit *limit);
#endif
