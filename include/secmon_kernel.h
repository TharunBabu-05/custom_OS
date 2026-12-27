#ifndef OUROS_SECMON_KERNEL_H
#define OUROS_SECMON_KERNEL_H
#include "secmon.h"
/* Task 597: the kernel side of the security monitor (kernel/core/secmon.c). */
bool secmon_active(void);
void secmon_report(struct secmon_event *);
bool secmon_command(const char *line);
#endif
