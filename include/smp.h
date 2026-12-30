#ifndef OS_SMP_H
#define OS_SMP_H

#define SMP_WORKER_LIMIT 7
#define SMP_WORKER_SHIFT 8
#define SMP_WORKER_SIZE (1 << SMP_WORKER_SHIFT)

#ifndef __ASSEMBLER__
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "arch.h"

struct exception_frame;
struct smp_worker;
struct fp_state;
struct app_args;
struct app_environment;
struct uos_memory_info;
struct uos_memory_pressure;
struct process;

static inline struct smp_worker *smp_current_worker(void) { return arch_cpu_local(); }

void smp_worker_exception(struct smp_worker *, struct exception_frame *);
unsigned smp_current_slot(void);
bool smp_command(const char *line, const void *dtb);
bool smp_shutdown(void);
/* Logical CPU numbers match scheduler lanes. Caller must quiesce EL0. */
bool smp_set_cpu_online(unsigned cpu, bool enable, bool *routed);
/* Enter PSCI CPU_SUSPEND standby (power state 0, context kept) with IRQs
 * masked; returns after a wakeup, or false if the firmware refused (task
 * 584). Only after cpu_idle_suspend_available(). */
bool smp_idle_suspend(void);
bool smp_probe_ipi(void);
struct smp_worker_counts {
    unsigned ready, parked, faulted, transitioning;
};
struct smp_worker_counts smp_count_workers(void);
/* SPI handoff. Boot CPU owns distributor programming. The
 * worker acknowledges the device with IRQs masked and publishes after EOI.
 * "auto" selects a vacant routed worker in round-robin order. */
int smp_spi_select(const char *affinity, uint8_t *target);
bool smp_spi_bind(unsigned worker, unsigned intid, bool recurring, bool (*ack)(void *), void *context);
struct smp_spi_result {
    uint64_t received, errors;
};
struct smp_spi_result smp_spi_read(unsigned worker);
/* Mask the SPI first. An unverified barrier leaves the binding published. */
bool smp_spi_unbind(unsigned worker);

struct smp_user_slice {
    struct exception_frame *frame;
    uint64_t ttbr0, stack, thread_pointer, quantum, deadline, begin, end;
    uint64_t kernel_stack; /* top of the thread's kernel stack, or 0 */
    uint64_t pid, caller_pid, tid, counter_hz, scalar_calls, file_timestamp;
    unsigned argc, permissions, scalar_kinds, uid, gid;
    /* The process FP/SIMD context. fp_used means it holds live state to
     * restore; fp_live means this CPU enabled EL0 access during the slice. */
    struct fp_state *fp;
    bool fp_used, fp_live;
    /* Immutable for the slice, for worker-local ARG, GETCWD and ENV_ENTRY. */
    const struct app_args *args;
    const struct app_environment *environment;
    const char *cwd;
    const struct uos_memory_info *memory;
    const struct uos_memory_pressure *pressure;
    const struct process *process;
    const struct process *descriptor_process;
    const uint8_t *syscall_filter;
    unsigned local_mask;
    unsigned connect_port; /* deferred security monitor event at the round boundary */
    unsigned io_wait_slot;
    size_t io_wait_bytes;
    bool io_wait_read, io_wait_stream;
    uint64_t local_calls, local_brokered;
    uint64_t pipe_bytes_read, pipe_bytes_written;
    bool irq_ok, deadline_hit, precise, isolated, budgeted, debug_child, filesystem_busy, raw_sockets;
    bool tickless;
};
static inline uint64_t smp_slice_deadline(const struct smp_user_slice *slice, uint64_t begin)
{
    uint64_t end = begin + slice->quantum;
    return slice->deadline && slice->deadline < end ? slice->deadline : end;
}
/* Return the preflighted worker count and worker-slot mask. Round frames
 * follow the selected worker slots in ascending order. The boot lane is optional. */
unsigned smp_user_workers(unsigned *mask);
unsigned smp_park_io_worker(unsigned worker_mask, unsigned sequence);
bool smp_resume_io_worker(unsigned slot);
/* A boot callback with no boot slice runs storage work alongside worker EL0. */
void smp_user_round(
    struct smp_user_slice *, unsigned worker_mask, uint64_t kernel_root, const struct smp_user_slice *boot_slice,
    void (*run_boot)(void *), void *context);
void smp_user_kick(void);
/* Task 582: a round is a barrier, so a lane that hands a call to the broker
 * early would wait for the longest slice. The boot CPU cuts the round at
 * `at` (earliest wins); smp_user_kick then interrupts the lanes still running. */
void smp_user_cut(uint64_t at);
void smp_user_console_wake(void);
enum { SMP_CUT_DIVISOR = 4000 }; /* the cut comes 250 us after an early return */
typedef void (*smp_hv_fn)(unsigned slot, void *context);
unsigned smp_hv_workers(unsigned *mask);
void smp_hv_round(
    const smp_hv_fn *lanes, void *const *contexts, unsigned worker_mask, void (*run_boot)(void *), void *boot_context);
void smp_hv_kick(unsigned worker_mask);
enum smp_io_kind { SMP_IO_BLOCK, SMP_IO_NET, SMP_IO_KINDS };
/* Run a bounded completion callback synchronously on one routed worker.
 * Return false before dispatch if the worker pool is busy or unavailable.
 * A requested mask may be reused only in the same quiescent I/O pass. */
bool smp_io_complete_routed(enum smp_io_kind kind, smp_hv_fn complete, void *context, unsigned *routed);
static inline bool smp_io_complete(enum smp_io_kind kind, smp_hv_fn complete, void *context)
{ return smp_io_complete_routed(kind, complete, context, NULL); }
#endif
#endif
