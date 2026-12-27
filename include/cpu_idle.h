#ifndef OUROS_CPU_IDLE_H
#define OUROS_CPU_IDLE_H
#include <stdbool.h>
#include <stdint.h>
#include "idle_governor.h"
void cpu_idle_start(unsigned cpu);
void cpu_idle_stop(unsigned cpu);
/* The state an idle CPU should enter with its next event until_ticks away
 * (0: unknown). WFI unless CPU_SUSPEND is available (task 584). */
enum idle_state cpu_idle_choose(unsigned cpu, uint64_t until_ticks);
/* Set by the architecture once the firmware's CPU_SUSPEND is known to work. */
void cpu_idle_set_suspend(bool available);
bool cpu_idle_suspend_available(void);
void cpu_idle_enter(unsigned cpu, enum idle_state state);
void cpu_idle_leave(unsigned cpu);
bool cpu_idle_command(const char *);
/* Time a CPU spent running and idle since boot (task 582); false when the
 * CPU is offline or out of range. */
bool cpu_idle_usage(unsigned cpu, uint64_t *active_us, uint64_t *idle_us);
#endif
