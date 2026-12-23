#ifndef OUROS_CPU_IDLE_H
#define OUROS_CPU_IDLE_H
#include <stdbool.h>
#include <stdint.h>
void cpu_idle_start(unsigned cpu);
void cpu_idle_stop(unsigned cpu);
void cpu_idle_enter(unsigned cpu, bool wfi);
void cpu_idle_leave(unsigned cpu);
bool cpu_idle_command(const char *);
#endif
