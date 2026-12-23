#ifndef OS_USER_TIMERS_H
#define OS_USER_TIMERS_H
#include "user_abi.h"
#include <stdbool.h>

/* Boot-CPU scheduler calls only. Times use the monotonic microsecond clock. */
int64_t user_timer_open(uint64_t owner);
int64_t user_timer_arm(uint64_t owner, uint64_t token, uint64_t now, uint64_t value, uint64_t interval, bool absolute);
int64_t user_timer_disarm(uint64_t owner, uint64_t token);
int64_t user_timer_info(uint64_t owner, uint64_t token, uint64_t now, struct uos_timer_info_us *out);
int64_t user_timer_read(uint64_t owner, uint64_t token, uint64_t now, uint64_t *out);
int64_t user_timer_close(uint64_t owner, uint64_t token);
int64_t user_timer_notify(uint64_t owner, uint64_t token, bool enabled);
uint64_t user_timers_next_deadline(void);
void user_timers_expire(uint64_t now, void (*notify)(uint64_t owner));
void user_timers_close_owner(uint64_t owner);
unsigned user_timers_count(void);
#endif
