#ifndef OS_NAMESPACE_H
#define OS_NAMESPACE_H
#include "vfs.h"
struct proc_output {
    char *data;
    size_t capacity, skip, used, total;
};
void proc_text(struct proc_output *, const char *);
void proc_number(struct proc_output *, uint64_t, unsigned base, unsigned width);
void namespace_init(const char *board);
void namespace_virtio(const struct block_device *);
void namespace_publish_mounts(void);
unsigned namespace_mount_mask(unsigned cpu);
bool process_proc_access(uint64_t owner, unsigned permission);
bool process_proc_pid(uint64_t pid);
bool process_proc_restricted(void);
bool process_proc_maps_access(uint64_t owner, uint64_t pid);
void process_proc_list(ramfs_emit, void *);
bool process_proc_write(uint64_t pid, bool maps, struct proc_output *);
/* /proc/vmstat and /proc/PID/fd (task 560). */
void process_proc_vmstat(struct proc_output *);
bool process_proc_fds(uint64_t pid, struct proc_output *);
void process_proc_table(bool detailed, struct proc_output *);
enum fs_result process_tty_read(uint64_t owner, void *, size_t, size_t *);
unsigned process_tty_ready(uint64_t owner);
bool process_tty_write(uint64_t owner);
bool process_tty_output(uint64_t owner, const void *, size_t);
bool process_random(void *, size_t);
#endif
