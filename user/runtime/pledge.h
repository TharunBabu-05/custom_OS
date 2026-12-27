#ifndef OUROS_PLEDGE_H
#define OUROS_PLEDGE_H
/* Promise groups for task 577's sandbox, in the manner of pledge:
 * stdio rpath wpath cpath inet proc exec ipc vm tty id env. Every system
 * call outside the granted groups returns EACCES (and is audited). With
 * at_exec the filter waits for the next exec. Losing inet, proc or the
 * write groups also drops the matching permission bits, so sockets and
 * writes reached through numbered descriptors are refused too. */
#include <stdbool.h>
#include <stdint.h>
int64_t uos_pledge(const char *promises, bool at_exec);
#endif
