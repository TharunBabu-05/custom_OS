#ifndef OUROS_RV_RUNTIME_INTERNAL_H
#define OUROS_RV_RUNTIME_INTERNAL_H
#include "virt.h"
#include "rv_hv.h"
#include "app_args.h"
#include "cpu.h"
#include "crypto.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "irq.h"
#include "platform_boot.h"
#include "virtio_mmio.h"
#include "ourfs_v7.h"
#include "persist.h"
#include "record_locks.h"
#include "sha256.h"
#include "tcp.h"
#include "udp.h"
#include "user_abi.h"
#include "sdk_caps.h"
#include "virtio_rng.h"
#include "syscall_policy.h"
#include <string.h>

enum {
    IMAGE_PAGES = 192,
    MMAP_FIRST = IMAGE_PAGES + 1,
    STACK_PAGES = 16,
    USER_SLOTS = 512,
    STACK_FIRST = USER_SLOTS - STACK_PAGES,
    MMAP_END = STACK_FIRST - 1,
    JIT_MAX_PAGES = 16,
    RV_REGION_MAX = 16,
    RV_PI_MAX = 16,
    DEPTH = 4,
    HANDLES = 8,
    USER_R = 2,
    USER_W = 4,
    USER_X = 8,
    USER_COW = 1 << 8,
    BOOT_CWD = -1,
    DATA_CWD = -2,
    PIPE_BYTES = 4096,
    PIPE_SLICE_MS = 5,
    RV_TCP_FD_FIRST = 4,
    LIB_PAGES = 48,
    LIB_FIRST = IMAGE_PAGES - LIB_PAGES
};
#define USER_TOP (RV_USER_CODE + USER_SLOTS * RV_PAGE)
#define IMAGE_END (RV_USER_CODE + IMAGE_PAGES * RV_PAGE)
#define LIB_BASE (RV_USER_CODE + LIB_FIRST * RV_PAGE)

struct rv_fpu_state {
    uint64_t f[32];
    uint32_t fcsr, pad;
};
struct rv_region {
    uint64_t base;
    uint32_t pages;
    uint8_t rights;
    bool used, jit, shared, file;
};
struct file {
    struct fat32_entry entry;
    char path[RAMFS_PATH_MAX];
    uint8_t *buf;
    size_t size, offset, capacity;
    uint32_t flags;
    unsigned numbered, record_inode;
    bool fat, data, writable, live;
    bool v7;
};
struct rv_pipe {
    unsigned char bytes[PIPE_BYTES];
    unsigned head, used;
    bool writer_closed, reader_closed;
};
enum pipe_wait { PIPE_READY, PIPE_READ_WAIT, PIPE_WRITE_WAIT, PIPE_NET_WAIT, PIPE_RECORD_WAIT, PIPE_FINISHED };
struct pipe_output {
    struct ourfs_v7_mutation *work;
    unsigned inode;
    uint32_t offset;
    size_t used;
    int64_t error;
    char buffer[RV_PAGE];
};
struct app {
    _Alignas(RV_PAGE) uint64_t root[512], middle[512], leaf[512];
    struct rv_fpu_state fpu;
    struct rv_region regions[RV_REGION_MAX];
    uint64_t pi_locks[RV_PI_MAX];
    uint64_t tcp_fds[UOS_NUMBERED_FD_MAX - RV_TCP_FD_FIRST];
    uint64_t entry, child, deadline, record_until, pid, next_namespace_pid;
    struct app *pid_namespace;
    struct app_args args;
    unsigned char image_sha256[32];
    struct uos_child_core fault, child_fault;
    struct file files[HANDLES];
    int cwd, status, child_status;
    char data_cwd[RAMFS_PATH_MAX];
    struct rv_pipe *reader, *writer;
    uint64_t context[32];
    enum pipe_wait pipe_wait;
    size_t write_needed, output_size;
    uint64_t user_entered, user_trapped;
    uint64_t network_until, network_next;
    unsigned network_irqs, network_generation;
    unsigned input_file, closed_streams;
    char *output;
    struct pipe_output *staged_output;
    bool streaming, resumed, finished, deferred;
    bool output_full;
    bool hv_fd, child_pending, record_interrupted;
    /* Sandbox permissions and syscall filter; zero allows everything. */
    struct syscall_policy policy;
};

uint64_t rv_slot_pa(const struct app *app, unsigned slot);
bool rv_check_user_range(const struct app *app, uint64_t address, size_t size, unsigned rights);
bool rv_copy_from_user(const struct app *app, void *dst, uint64_t address, size_t size);
int64_t rv_prepare_user_write(struct app *app, uint64_t address, size_t size);
bool rv_copy_to_user(struct app *app, uint64_t address, const void *src, size_t size);
void rv_set_deadline(uint64_t deadline);
int64_t rv_spawn(struct app *p, uint64_t args_va, uint64_t seconds, uint64_t io, uint64_t flags);
int64_t rv_fork_app(struct app *p, struct exception_frame *frame, bool new_pid_namespace);
void rv_resume_record_child(struct app *parent, bool wait);
int64_t rv_stream_pipe_output(struct pipe_output *output, const char *data, size_t bytes);
int64_t rv_pipeline_syscall(struct app *p, const uint64_t *regs, bool chain);
int64_t rv_pipe_write(struct app *p, const char *data, size_t bytes);
int64_t rv_pipe_read(struct app *p, char *out, size_t bytes);
struct rv_region *rv_find_region(struct app *app, uint64_t base, uint32_t pages);
int64_t rv_vm_map(struct app *app, uint64_t req_va, uint64_t bytes, uint64_t prot, uint64_t flags);
int64_t rv_vm_unmap(struct app *app, uint64_t base, uint64_t bytes, bool exact_zero);
int64_t rv_vm_resize(struct app *app, uint64_t base, uint64_t new_pages);
int64_t rv_vm_protect(struct app *app, uint64_t base, uint64_t bytes, uint64_t prot);
int64_t rv_pi_call(struct app *p, uint64_t addr, uint64_t val, bool wake);
bool rv_equals(const char *a, const char *b);
bool rv_path_copy(struct app *app, uint64_t address, uint64_t length, char path[RAMFS_PATH_MAX]);
const char *rv_boot_path(const struct app *app, const char *path);
size_t rv_text_length(const char *text);
bool rv_data_route(const struct app *app, const char *path);
const char *rv_data_path(const struct app *app, const char *path, char result[RAMFS_PATH_MAX]);
int64_t rv_data_error(enum fs_result r);
enum fs_result rv_mount_v7(const struct block_device *device);
bool rv_v7_writable(void);
bool rv_data_writable(void);
enum fs_result rv_data_sync(void);
enum fs_result rv_data_read(const char *path, size_t offset, void *out, size_t count, size_t *got);
enum fs_result rv_data_list(const char *path, ramfs_emit emit, void *context);
enum fs_result
rv_v7_replace(const char *path, size_t size, size_t offset, const void *bytes, size_t count, bool preserve);
enum fs_result rv_data_replace(const char *path, const void *bytes, size_t count);
enum fs_result rv_data_namespace(uint64_t call, const char *path, const char *target, bool directory);
int64_t rv_read_line(struct app *app, char *line, size_t capacity);
enum fs_result rv_data_stat(const char *path, bool *directory, uint64_t *size);
int64_t rv_stat_file(struct app *p, const char *path, struct uos_entry *out);
bool rv_v7_path_busy(const char *path, bool write, bool subtree);
int64_t rv_open_file(struct app *app, const char *path, unsigned flags);
int64_t rv_close_file(struct app *app, struct file *file);
int64_t rv_file_read(struct file *file, void *out, size_t capacity);
int64_t rv_syscall(struct app *p, struct exception_frame *frame);
extern struct app rv_apps[DEPTH];
extern struct record_locks rv_file_records;
extern struct app rv_stages_pool[UOS_PIPE_STAGES];
extern const char *rv_pipeline_destination;
extern struct fat32_volume rv_boot_volume;
extern struct persist_volume rv_data_volume;
extern struct block_device rv_v7_device;
extern struct ourfs_v7_volume rv_v7_volume;
extern bool rv_v7_failed;
extern unsigned rv_network_generation, rv_network_parks;
extern bool rv_skip_lf;
struct listing {
    unsigned remaining;
    bool found;
    struct uos_entry entry;
};
void rv_list_ram(const char *name, bool directory, size_t bytes, void *context);
bool rv_list_boot(const struct fat32_entry *entry, void *context);
#endif
