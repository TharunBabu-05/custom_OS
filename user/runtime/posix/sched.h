#ifndef OUROS_SCHED_H
#define OUROS_SCHED_H
#include <sys/types.h>

typedef struct {
    uint64_t bits;
} cpu_set_t;
#define CPU_SETSIZE 64

static inline void CPU_ZERO(cpu_set_t *set) { set->bits = 0; }
static inline void CPU_SET(unsigned cpu, cpu_set_t *set)
{
    if (cpu < CPU_SETSIZE) { set->bits |= UINT64_C(1) << cpu; }
}
static inline int CPU_ISSET(unsigned cpu, const cpu_set_t *set)
{ return cpu < CPU_SETSIZE && (set->bits & (UINT64_C(1) << cpu)) != 0; }

int sched_getaffinity(pid_t, size_t, cpu_set_t *);
int sched_setaffinity(pid_t, size_t, const cpu_set_t *);
#endif
