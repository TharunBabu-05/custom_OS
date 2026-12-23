#ifndef OS_TASK_H
#define OS_TASK_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
enum { TASK_LIMIT = 4, TASK_STACK_BYTES = 16384, TASK_GUARD_BYTES = 4096, TASK_STACK_STRIDE = 20480 };
enum { NETWORK_STACK_SLOT = TASK_LIMIT - 1, TASK_STACK_COUNT = TASK_LIMIT + 1 };
enum task_status { TASK_UNUSED, TASK_READY, TASK_RUNNING, TASK_SLEEPING, TASK_MUTEX_WAIT, TASK_EXITED, TASK_CANCELLED };
enum task_result { TASK_OK, TASK_ARGUMENT, TASK_STATE, TASK_FULL, TASK_OVERFLOW };
struct task_record {
    enum task_status status;
    uint64_t deadline, dispatches, yields, sleeps, wakes;
    int exit_code;
    unsigned priority, effective;
};
struct task_queue {
    struct task_record tasks[TASK_LIMIT];
    int current;
    unsigned cursor;
    uint64_t switches;
};
/* Single-core EL1 task policy. Runtime callers mask IRQs on queue changes. */
void task_queue_init(struct task_queue *);
enum task_result task_add(struct task_queue *, unsigned *id);
int task_pick(struct task_queue *, uint64_t now);
enum task_result task_yield_policy(struct task_queue *);
enum task_result task_sleep_policy(struct task_queue *, uint64_t now, uint64_t delay);
enum task_result task_exit_policy(struct task_queue *, int exit_code);
bool task_queue_done(const struct task_queue *);
void task_cancel_all(struct task_queue *);
const char *task_status_text(enum task_status);
/* AAPCS64 procedure-call context: x19..x30 and SP. Context transfers only at
 * explicit calls, not at arbitrary interrupted instructions. SIMD disabled. */
struct task_context {
    uint64_t x[12], sp;
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};
_Static_assert(offsetof(struct task_context, sp) == 96, "context SP offset");
#ifdef OUROS_DEBUG_MEMORY
_Static_assert(offsetof(struct task_context, guard_address) == 104, "context guard pointer offset");
void task_seed_guard(struct task_context *);
#endif
extern unsigned char task_stacks[TASK_STACK_COUNT][TASK_STACK_STRIDE];
bool task_command(const char *);
bool task_yield(void);
bool task_sleep_ms(unsigned milliseconds);
void task_exit(int code) __attribute__((noreturn));
void task_context_switch(struct task_context *old, const struct task_context *next);
uint64_t task_context_selftest(unsigned rounds);
uint64_t task_file_owner(void);
void task_preempt_disable(void);
void task_preempt_enable(void);
void task_timer_preempt(void);
/* Boot CPU, entered with IRQs masked. Computation may use only its own
 * argument and stack. The caller retains the argument until completion. */
bool task_compute_step(void (*run)(void *), void *argument, uint64_t flags);
void task_compute_cancel(const void *argument);
struct task_mutex {
    unsigned owner;
    struct task_mutex *next;
}; /* zero-initialize */
bool task_mutex_lock(struct task_mutex *);
bool task_mutex_unlock(struct task_mutex *);
#endif
