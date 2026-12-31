#ifndef OS_PROCESS_H
#define OS_PROCESS_H
#include "exception.h"
#include "app_args.h"
#include "tcp.h"
enum { PROCESS_LIMIT = 8, SERVICE_LIMIT = 3, SERVICE_NAME_MAX = 15 };
enum { PROCESS_BATCH_SECONDS = 2, PROCESS_MULTI_MAX_SECONDS = 30 };
/* Routed workers that multicore EL0 needs besides the boot CPU. */
enum { PROCESS_MULTI_MIN_WORKERS = 2 };
void process_setup(uintptr_t dtb);
/* Foreground EL0 batch with timer slices and boot-CPU kernel brokering.
 * 0 = all exited successfully, 1 = contained process failure, 2 = refused. */
int process_run(const char *const *paths, unsigned count);
int process_run_multi(const char *const *paths, unsigned count, unsigned seconds);
int process_run_repeated(const char *const *paths, unsigned count, unsigned repeat, unsigned seconds, bool multicore);
int process_exec(const struct app_args *args);
int process_exec_timed(const struct app_args *args, unsigned seconds);
int process_terminal(const struct app_args *args, unsigned seconds);
int process_boot_init(const struct app_args *args);
int process_shell_vts(void);
int process_shell_desktop(void);
struct uos_credentials;
int process_shell_desktop_as(const struct uos_credentials *);
void process_desktop_size(unsigned vt, unsigned columns, unsigned rows);
unsigned process_desktop_paste(unsigned vt, const void *, unsigned);
bool process_desktop_client(uint64_t owner);
unsigned process_desktop_uid(unsigned vt);
int64_t process_desktop_stop_task(unsigned vt, uint64_t pid);
unsigned process_desktop_services(char names[][SERVICE_NAME_MAX + 1], bool *enabled, unsigned capacity);
struct local_packet;
int64_t process_send_file(uint64_t socket, struct local_packet *reply, uint64_t owner, uint64_t file);
bool process_pty_size(uint64_t owner, unsigned *columns, unsigned *rows);
/* Dedicated boot shell session. An image replacing the shell gets a deadline. */
int process_shell(void);
int process_shell_multi(void);
bool process_tools_test(void);
void process_info(void);
void process_capacity(unsigned *foreground, unsigned *services);
bool process_set_capacity(unsigned foreground, unsigned services);
bool process_set_page_budgets(unsigned foreground, unsigned services);
void process_page_budget_info(void);
void process_asid_info(void);
/* Page owners for pageaudit (task 532): every live process's page-table
 * pages must be table frames, and its resident pages live user frames. */
void process_page_owners(uint64_t *checked, uint64_t *bad);
/* -DebugMemory kernels audit page owners after every fork. */
void process_page_owner_stats(uint64_t *audits, uint64_t *faults, uint64_t *pages);
/* vmaudit: audit every live TTBR0 root now and print the running totals. */
void process_vm_audit(void);
void process_elf_share_info(void);
void process_fork_info(void);
void process_oom_info(void);
/* Monitor "kernellatency [reset]": how long handled EL0 exceptions blocked. */
void process_latency_info(bool reset);
void process_vm_pressure(unsigned low, unsigned high);
void process_io_park(unsigned cycles, bool reset);
bool process_restore_disk_swap(void);
bool process_compact_run(uint64_t physical, unsigned pages, unsigned *moved);
bool process_compact_test(void);
void process_wait_info(void);
/* A null name selects the default monitor service. */
enum { SERVICE_DEFAULT_RETRIES = 2, SERVICE_MAX_RETRIES = 255 };
struct process_service_limits {
    unsigned uid, gid, pages, permissions, retries, bind_port;
    unsigned interval_seconds, budget_seconds;
    unsigned cpu_quota_ms, cpu_period_ms, descriptors;
    bool custom_retries;
    bool critical;
    struct tcp_binding binding;
    char sandbox_root[96];
    uint8_t sandbox_peer[4], sandbox_interface;
    uint16_t sandbox_port;
};
bool process_service_start_limited(
    const struct app_args *args, const char *name, const char *dependency, const struct process_service_limits *limits);
bool process_service_start(const struct app_args *args, const char *name, const char *dependency, unsigned permissions);
bool process_service_configured(const char *name);
bool process_service_restart(const char *name);
const char *process_desktop_service_request(unsigned vt, const char *name, bool restart);
const char *process_desktop_service_result(void);
bool process_service_roll(const char *old, const char *candidate, unsigned port, const struct app_args *);
void process_service_stop(const char *name);
bool process_service_forget(const char *name);
void process_service_info(const char *name);
void process_service_list(void);
void process_service_matrix(void);
struct service_summary {
    unsigned configured, active, failed, scheduled, restricted;
};
struct service_summary process_service_summary(void);
bool process_service_uses_path(const char *path);
unsigned process_revoke_uid(unsigned uid);
void process_service_step(void);
/* Monitor loop: idle until an interrupt or deadline when nothing can run. */
void process_monitor_idle(void);
bool process_test(void);
bool process_hv_access(uint64_t owner);
unsigned process_merge_anonymous(uint64_t first, uint64_t second);
bool process_command(const char *line);
bool app_file_command(const char *verb, const char *arguments);
/* Called only for lower-AArch64 sync/IRQ frames after IRQ acknowledgement. */
bool process_exception(struct exception_frame *, unsigned timer_events, bool irq_ok);
struct smp_user_slice;
/* Scalar SVCs with immutable per-dispatch inputs and no user-memory access. */
bool process_slice_syscall(struct smp_user_slice *, struct exception_frame *);
/* Load or trap EL0 FP/SIMD for a slice, then save it when the slice ends. */
void process_slice_fp_enter(struct smp_user_slice *);
void process_slice_fp_exit(struct smp_user_slice *);
/* Print the process and thread that own the kernel stack with this top. */
void process_report_kernel_stack(uint64_t top);
/* Monitor report of the kernel compute jobs (computeinfo). */
void process_compute_info(void);
#endif
