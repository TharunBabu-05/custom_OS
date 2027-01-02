#ifndef OUROS_X86_RUNTIME_INTERNAL_H
#define OUROS_X86_RUNTIME_INTERNAL_H
#include "platform_boot.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "app_args.h"
#include "byte_pipe.h"
#include "crypto.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "ourfs_v7.h"
#include "persist.h"
#include "ramfs.h"
#include "record_locks.h"
#include "sha256.h"
#include "tcp.h"
#include "udp.h"
#include "user_abi.h"
#include "sdk_caps.h"
#include "virtio_pci.h"
#include "framebuffer.h"
#include "x86_platform.h"
#include "x86_uefi.h"
#include "pc_storage.h"
#include "partition.h"
#include "ps2_keyboard.h"
#include "edf.h"
#include "syscall_policy.h"

#define USER_BASE APP_VA_BASE
#define ARENA_BASE X86_ARENA_BASE
#define ARENA_BYTES X86_ARENA_BYTES
#define NOEXEC (UINT64_C(1) << 63)
#define FRAME_ADDRESS UINT64_C(0x000ffffffffff000)

enum {
    PRESENT = 1,
    WRITABLE = 2,
    USER = 4,
    COW = 1 << 9,
    PAGE = X86_PAGE,
    USER_SLOTS = 512,
    HEAP_FIRST = 256,
    STACK_SLOTS = 32,
    STACK_FIRST = USER_SLOTS - STACK_SLOTS,
    HEAP_END = STACK_FIRST - 1,
    PROCESS_SLOTS = 12,
    MM_SLOTS = 12,
    VM_REGION_MAX = 16,
    DATA_HANDLES = 8,
    JIT_MAX_PAGES = 16,
    PI_MUTEX_LIMIT = 16,
    COM = 0x3f8,
    UART_IRQ = 4,
    EXIT_FAULT = 125,
    EXIT_TIMEOUT = 124,
    EXIT_CANCEL = 143,
    X86_USB_PDPT_SLOT = 6
};

enum proc_state { PROC_FREE = 0, PROC_RUNNABLE, PROC_RUNNING, PROC_BLOCKED, PROC_ZOMBIE, PROC_RESERVED };
enum wait_kind {
    WAIT_NONE = 0,
    WAIT_CHILD,
    WAIT_THREAD,
    WAIT_PI,
    WAIT_PIPELINE,
    WAIT_PIPE_READ,
    WAIT_PIPE_WRITE,
    WAIT_EVENT,
    WAIT_RECORD,
    WAIT_POSIX_CHILD
};

struct vm_region {
    uint64_t base;
    uint32_t pages;
    uint8_t rights;
    bool used, jit, shared, file;
};

struct addr_space {
    _Alignas(PAGE) uint64_t pml4[512], pdpt[512], pd[512], pt[512];
    uint32_t refcount;
    bool active;
    struct vm_region regions[VM_REGION_MAX];
    unsigned char image_sha256[32];
};

struct data_handle {
    char path[RAMFS_PATH_MAX];
    struct fat32_entry boot_entry;
    uint8_t *buf;
    uint32_t cursor, size, capacity, flags;
    unsigned numbered, record_inode;
    bool used, boot, writable, v7;
};

struct process {
    _Alignas(16) unsigned char fpu[512];
    struct exception_frame frame;
    struct addr_space *mm;
    struct app_args args;
    struct data_handle files[DATA_HANDLES];
    uint64_t tcp_fds[UOS_NUMBERED_FD_MAX - 3];
    uint64_t pid, parent_pid, wait_pid, fs_base;
    uint64_t local_pid, parent_view_pid, next_namespace_pid, namespace_owner;
    unsigned namespace_mask;
    bool namespace_root, namespace_closing;
    uint64_t thread_stack_base;
    uint32_t thread_stack_pages;
    uint64_t deadline_tick, event_until;
    uint64_t record_until;
    uint64_t user_ticks, ready_ticks;
    struct edf_task edf;
    uint64_t edf_rejoin;
    struct uos_child_core core;
    enum proc_state state;
    enum wait_kind wait_kind;
    unsigned pipe_stage, stream_input, stream_output, closed_streams;
    int stream_error;
    size_t pipe_wait_bytes;
    uint32_t affinity, cpuset, visited_mask, last_cpu, slice_left;
    unsigned quantum_ticks;
    unsigned exit_status, stop_signal;
    bool is_thread, cancel_pending, faulted, record_interrupted;
    /* Sandbox permissions and syscall filter; zero allows everything. */
    struct syscall_policy policy;
};

static inline unsigned x86_quantum(const struct process *p)
{ return p->quantum_ticks ? p->quantum_ticks : UOS_SCHED_NORMAL; }

/* One foreground pipeline, serialized by sched_lock. Each ring has one reader and writer. */
struct x86_pipeline {
    struct process *parent, *stages[UOS_PIPE_STAGES];
    struct byte_pipe rings[UOS_PIPE_STAGES - 1];
    int status[UOS_PIPE_STAGES];
    struct data_handle output;
    uint32_t initial_output_size;
    unsigned count, remaining;
};

struct x86_pi_lock {
    struct addr_space *mm;
    uint64_t address;
    struct process *owner;
    bool died;
};

void x86_out8(uint16_t port, uint8_t value);
uint32_t x86_in32(uint16_t port);
uint64_t x86_read_tsc(void);
uint64_t x86_now_us(void);
uint64_t x86_now_ticks(void);
uint64_t x86_now_ms(void);
bool x86_pmm_alloc(uint64_t *physical);
bool x86_pmm_free(uint64_t physical);
uint64_t x86_pmm_free_pages(void);
bool x86_kheap_check(void);
void x86_poll_net(void);
#ifdef OUROS_X86_SHARED_CORE
void x86_shared_boot(const struct block_device *, const struct partition_id *, const struct memory_range *);
bool x86_shared_timer(struct exception_frame *);
#endif
bool x86_boot_path_copy(struct addr_space *mm, uint64_t source, uint64_t bytes, char out[RAMFS_PATH_MAX]);
bool x86_data_path(struct addr_space *mm, uint64_t source, uint64_t bytes, char out[RAMFS_PATH_MAX]);
int64_t x86_data_result(enum fs_result result);
enum fs_result x86_data_sync(void);
enum fs_result x86_v7_mutation(
    uint64_t call, uint64_t op, const char *path, const char *target, uint64_t flags, const void *data, size_t bytes);
int64_t x86_commit_process_file(const struct data_handle *file, const uint32_t *initial);
int64_t x86_close_file_handle(struct process *p, struct data_handle *file, bool commit);
int64_t x86_data_io_path(struct process *p, const struct exception_frame *frame, const char *open_path);
int64_t x86_data_io(struct process *p, const struct exception_frame *frame);
void x86_uart_init(void);
void x86_console_keyboard(bool present);
bool x86_console_keyboard_present(void);
bool x86_usb_keyboard_init(const struct x86_efi_handoff *);
int x86_usb_keyboard_getc(void);
void x86_usb_keyboard_shutdown(void);
uint64_t x86_console_idle_count(void);
void x86_poll_power_button(void);
int64_t x86_readline(struct process *p, uint64_t pointer, uint64_t capacity);
struct process *x86_find_process_locked(uint64_t pid);
struct process *x86_find_child_locked(const struct process *, uint64_t);
uint64_t x86_visible_pid(const struct process *);
void x86_load_mm_cr3(const struct addr_space *mm);
struct addr_space *x86_mm_alloc_new(void);
void x86_mm_release(struct addr_space *mm);
bool x86_break_cow_locked(struct addr_space *mm, unsigned slot, bool *need_shootdown);
bool x86_copy_user_locked(
    struct addr_space *mm, uint64_t user_va, void *kernel_buf, size_t bytes, bool write, bool *need_shootdown);
bool x86_copy_from_user(struct addr_space *mm, void *dst, uint64_t user_va, size_t bytes);
bool x86_copy_to_user(struct addr_space *mm, uint64_t user_va, const void *src, size_t bytes);
bool x86_check_user_range(struct addr_space *mm, uint64_t user_va, size_t bytes, bool write);
bool x86_check_user_code(struct addr_space *mm, uint64_t rip);
uint64_t x86_map_user_page_locked(struct addr_space *mm, unsigned slot, uint64_t flags);
int64_t x86_vm_map(
    struct addr_space *mm, uint64_t req_va, uint64_t bytes, uint64_t prot, uint64_t flags,
    const unsigned char *file_data);
int64_t x86_vm_unmap_region(struct addr_space *mm, uint64_t base, uint64_t bytes, bool exact_zero);
int64_t x86_vm_resize_region(struct addr_space *mm, uint64_t base, uint64_t new_pages);
int64_t x86_vm_protect_region(struct addr_space *mm, uint64_t base, uint64_t bytes, uint64_t prot);
bool x86_load_user(
    struct addr_space *mm, const struct app_args *args, struct app_args *args_out, struct exception_frame *frame);
void x86_wakeup_idle_cpu_locked(unsigned mask);
struct process *x86_pick_next_locked(unsigned cpu_slot);
struct process *x86_deadline_next_locked(unsigned cpu_slot, uint64_t now);
bool x86_switch_to_next_in_trap(struct exception_frame *frame);
void x86_park_current_locked(
    struct process *p, struct exception_frame *frame, enum wait_kind wait, struct x86_lock_guard guard, bool *switched);
void x86_stop_all_timers(void);
void x86_terminate_current(struct exception_frame *frame, unsigned status, unsigned signal);
int64_t x86_start_child(struct process *active, const struct exception_frame *frame, bool fork, bool new_namespace);
int64_t x86_create_thread(struct process *active, const struct exception_frame *frame);
int64_t x86_replace_process(struct process *active, struct exception_frame *frame);
/* UOS_SYS_POLICY_GET and UOS_SYS_POLICY_RESTRICT (shared rules, syscall_policy.h). */
int64_t x86_policy_call(struct process *p, const struct exception_frame *frame);
int64_t x86_block_wait_locked(
    struct process *active, struct exception_frame *frame, uint64_t target_pid, bool thread, bool *switched);
int64_t x86_waitpid(struct process *parent, struct exception_frame *frame, bool *switched);
void x86_yield_to_scheduler(struct process *active, struct exception_frame *frame, bool *switched);
struct byte_pipe *x86_stage_pipe(const struct process *p, bool reading);
void x86_wake_pipe_waiters_locked(uint64_t now);
void x86_close_stage_endpoint_locked(struct process *p, bool reading);
int64_t x86_start_pipeline(struct process *p, struct exception_frame *frame, bool *switched);
int64_t x86_standard_io(
    struct process *p, struct exception_frame *frame, unsigned fd, uint64_t address, uint64_t bytes, bool *switched);
void x86_print_hex64(uint64_t value);
_Noreturn void x86_fault_detail(const char *tag, const struct exception_frame *frame, uint64_t cr2);
void x86_interrupt_init(unsigned bsp_lapic, const struct acpi_pc *platform);
extern struct x86_pipeline x86_pipeline;
extern struct addr_space x86_mms[MM_SLOTS];
extern struct process x86_processes[PROCESS_SLOTS];
extern struct x86_pi_lock x86_pi_locks[PI_MUTEX_LIMIT];
extern unsigned x86_rr_cursor[X86_AP_LIMIT];
extern uint64_t x86_next_pid;
extern struct fat32_volume x86_boot_volume;
extern struct persist_volume x86_data_volume;
extern struct ourfs_v7_volume x86_data_v7;
extern bool x86_v7_failed;
extern bool x86_shell_running;
extern uint64_t x86_free_pages;
extern uint64_t x86_tsc_base, x86_tsc_per_us;
extern struct x86_spinlock x86_fs_lock, x86_vm_lock, x86_alloc_lock, x86_net_lock, x86_sched_lock;
extern struct record_locks x86_file_records;
extern unsigned x86_record_open_refs[OURFS_V7_INODES + 1];
extern const struct platform_ops x86_ops;
extern unsigned char x86_fpu_default[512];
#endif
