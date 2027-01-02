/* Bind the portable process core to the PC boot disk and interrupt entry. */
#include "runtime_internal.h"
#include "console.h"
#include "cpu.h"
#include "crash.h"
#include "crypto_ce.h"
#include "debug_rsp.h"
#include "desktop_clipboard.h"
#include "exception.h"
#include "fb_desktop.h"
#include "flight.h"
#include "fpsimd.h"
#include "irq.h"
#include "mmu.h"
#include "namespace.h"
#include "network_worker.h"
#include "ourhv.h"
#include "platform_health.h"
#include "process.h"
#include "qemu_peripherals.h"
#include "smp.h"
#include "smp_lock.h"
#include "task.h"
#include "vfs.h"
#include "virtio_balloon.h"

static struct block_device boot_disk;
static struct memory_range ram;
static uint64_t started, deadline;
static unsigned timer_events;
static bool timer_ready;
unsigned flight_recording, flight_scripts;

uint64_t timer_ticks(void) { return x86_now_us(); }
uint64_t timer_frequency(void) { return 1000000; }
uint64_t cpu_uptime_ticks(void) { return timer_ticks() - started; }

uint64_t irq_save(void) { return x86_irq_save(); }
void irq_restore(uint64_t state) { x86_irq_restore(state); }
void irq_fatal_stop(void) { x86_fault_msg("FAIL: x86 shared IRQ stop.\n"); }
bool irq_timer_running(void) { return timer_ready; }
bool irq_console_interrupts(void) { return false; }
uint64_t irq_timer_delivered(void) { return x86_now_ticks(); }
uint64_t irq_timer_interrupts(void) { return x86_now_ticks(); }
struct irq_counters irq_read_counters(void)
{ return (struct irq_counters){.timer_running = timer_ready, .delivered = x86_now_ticks()}; }
void irq_process_deadline(uint64_t at) { deadline = at; }
void irq_process_tickless(uint64_t at) { irq_process_deadline(at); }

void irq_idle_wait(uint64_t state, uint64_t at, bool poll)
{
    (void)poll;
    if (!ARCH_IRQ_MASKED(state) && (!at || timer_ticks() < at)) { __asm__ volatile("sti; hlt; cli" ::: "memory"); }
}

bool x86_shared_timer(struct exception_frame *frame)
{
    if (!timer_ready || !x86_this_cpu()->is_bsp) { return false; }
    timer_events = IRQ_PERIODIC_TICK;
    if (deadline && timer_ticks() >= deadline) {
        timer_events |= IRQ_PROCESS_DEADLINE;
        deadline = 0;
    }
    if (arch_frame_to_user(frame) && !x86_user_exception(frame)) { x86_fault_detail("shared-timer", frame, 0); }
    timer_events = 0;
    return true;
}

static void user_exception(struct exception_frame *frame)
{
    if (!process_exception(frame, timer_events, true)) { x86_fault_detail("shared-user", frame, frame->cr2); }
}
void exception_dispatch_handoff(bool dispatch) { (void)dispatch; }

bool mmu_enabled(void) { return arch_address_space_current() != 0; }
unsigned mmu_asid_bits(void) { return 8; }
bool mmu_dma_compatible(void) { return mmu_enabled() && ram.size; }
static bool within(uint64_t base, uint64_t bytes, uint64_t start, size_t length)
{ return length && length <= bytes && start >= base && start - base <= bytes - length; }
bool mmu_dma_buffer(uint64_t physical, size_t bytes)
{
    if (within(ram.base, ram.size, physical, bytes)) { return true; }
    for (unsigned slot = 0; slot < TASK_STACK_COUNT; ++slot) {
        if (within((uintptr_t)task_stacks[slot] + TASK_GUARD_BYTES, TASK_STACK_BYTES, physical, bytes)) { return true; }
    }
    return false;
}
bool mmu_user_page(uint64_t physical)
{ return !(physical & (PAGE_SIZE - 1)) && within(ram.base, ram.size, physical, PAGE_SIZE); }
void mmu_clean_user_code(uint64_t physical) { (void)physical; }
void mmu_publish_user_code(void)
{
    /* Serialize instruction fetch on this CPU after publishing generated code. */
    unsigned a = 0, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d)::"memory");
}

/* APs service hardware IPIs while the shared core uses the boot CPU. */
unsigned smp_current_slot(void) { return SMP_LOCK_BOOT; }
unsigned smp_user_workers(unsigned *mask)
{
    *mask = 0;
    return 0;
}
struct smp_worker_counts smp_count_workers(void) { return (struct smp_worker_counts){0}; }
bool smp_set_cpu_online(unsigned slot, bool online, bool *routed)
{
    (void)slot;
    (void)online;
    if (routed) { *routed = false; }
    return false;
}
unsigned smp_park_io_worker(unsigned mask, unsigned sequence)
{
    (void)mask;
    (void)sequence;
    return SMP_WORKER_LIMIT;
}
bool smp_resume_io_worker(unsigned slot)
{
    (void)slot;
    return false;
}
void smp_user_kick(void) {}
void smp_user_cut(uint64_t at) { (void)at; }
void smp_user_round(
    struct smp_user_slice *s, unsigned mask, uint64_t root, const struct smp_user_slice *boot, void (*run)(void *),
    void *context)
{
    (void)s;
    (void)root;
    (void)boot;
    if (mask) { x86_fault_msg("FAIL: x86 shared worker mask.\n"); }
    if (run) { run(context); }
}

bool arch_kernel_stack_alloc(uint64_t *top)
{
    *top = 0;
    return false;
}
void arch_kernel_stack_free(uint64_t top)
{
    if (top) { x86_fault_msg("FAIL: unknown x86 kernel stack.\n"); }
}
unsigned arch_kernel_stack_pages(uint64_t top)
{
    (void)top;
    return 0;
}
void arch_kernel_stack_select(uint64_t top)
{
    if (top) { x86_fault_msg("FAIL: unknown x86 kernel stack.\n"); }
}
void arch_kernel_park(struct task_context *save)
{
    (void)save;
    x86_fault_msg("FAIL: x86 kernel park requires a private stack.\n");
}
void arch_kernel_resume(const struct task_context *next)
{
    (void)next;
    x86_fault_msg("FAIL: x86 kernel resume requires a private stack.\n");
}

bool storage_boot_device(struct block_device *out)
{
    if (!out || !boot_disk.read) { return false; }
    *out = boot_disk;
    return true;
}
unsigned storage_boot_partition(void) { return vfs_boot_mounted() ? 1 : 0; }
unsigned storage_trial_partition(void) { return 0; }
void platform_storage_info(void)
{
    console_write(boot_disk.name ? boot_disk.name : "x86 boot disk unavailable");
    console_write("\n");
}

bool ourhv_available(void) { return false; }
void ourhv_close_owner(uint64_t owner) { (void)owner; }
enum fs_result ourhv_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes)
{
    (void)owner;
    (void)request;
    (void)data;
    (void)bytes;
    return FS_NOT_READY;
}
/* These optional devices have no binding to the shared runtime on x86-64. */
void arch_debug_program(bool step, uint64_t watch)
{
    (void)step;
    (void)watch;
}
bool arch_debug_watch_available(void) { return false; }
void balloon_service(void) {}
bool balloon_poll_needed(void) { return false; }
bool debug_rsp_attached(void) { return false; }
unsigned crypto_ce_features(void) { return 0; }
void flight_preempt(bool kernel) { (void)kernel; }
void flight_record(unsigned kind, uint64_t now, uint64_t code, uint64_t value, uint64_t elapsed)
{
    (void)kind;
    (void)now;
    (void)code;
    (void)value;
    (void)elapsed;
}
bool qemu_ipv6_bindable(const uint8_t *address)
{
    (void)address;
    return false;
}
int64_t qemu_ipv6_socket(uint64_t owner, unsigned kind, const struct uos_ipv6_peer *peer)
{
    (void)owner;
    (void)kind;
    (void)peer;
    return UOS_ERROR;
}
bool qemu_loopback_route(unsigned cpu)
{
    (void)cpu;
    return false;
}
bool qemu_nvme_attach(uintptr_t dtb, unsigned slot, struct block_device *device)
{
    (void)dtb;
    (void)slot;
    (void)device;
    return false;
}
bool qemu_nvme_detach(unsigned slot)
{
    (void)slot;
    return false;
}
void platform_health_service(bool poll) { (void)poll; }
void qemu_audio_service(void) {}
bool qemu_audio_streaming(void) { return false; }
bool qemu_audio_capturing(void) { return false; }
size_t qemu_audio_room(void) { return 0; }
size_t qemu_audio_capture_avail(void) { return 0; }
bool qemu_audio_write(const void *data, size_t bytes)
{
    (void)data;
    (void)bytes;
    return false;
}
bool qemu_audio_read(void *data, size_t bytes)
{
    (void)data;
    (void)bytes;
    return false;
}
bool qemu_audio_capture_start(void) { return false; }
bool qemu_audio_capture_stop(void) { return false; }
bool qemu_audio_info_snapshot(uint32_t *streaming, uint32_t *capturing, uint32_t *tx_room, uint32_t *rx_available)
{
    *streaming = *capturing = *tx_room = *rx_available = 0;
    return false;
}
void fb_desktop_canvas_release(uint64_t owner) { (void)owner; }
enum fs_result fb_desktop_canvas_write(uint64_t owner, uint64_t offset, const void *data, size_t bytes, size_t *written)
{
    (void)owner;
    (void)offset;
    (void)data;
    (void)bytes;
    *written = 0;
    return FS_NOT_READY;
}
enum fs_result fb_desktop_canvas_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes)
{
    (void)owner;
    (void)request;
    (void)data;
    (void)bytes;
    return FS_NOT_READY;
}
bool fb_desktop_active(void) { return false; }
void desktop_clip_clear(void) {}
void fb_desktop_service(void) {}
bool fb_desktop_locked(void) { return false; }
int fb_desktop_focus_key(void) { return -1; }
bool fb_desktop_key(int key)
{
    (void)key;
    return false;
}
void fb_desktop_pointer(int x, int y, bool absolute, unsigned buttons, int wheel)
{
    (void)x;
    (void)y;
    (void)absolute;
    (void)buttons;
    (void)wheel;
}
bool crash_enabled(void) { return false; }
void crash_user(
    const struct exception_frame *frame, uint64_t sp, uint64_t low, uint64_t top, const char *name, uint64_t bias,
    uint64_t pid, crash_read read, void *ctx)
{
    (void)frame;
    (void)sp;
    (void)low;
    (void)top;
    (void)name;
    (void)bias;
    (void)pid;
    (void)read;
    (void)ctx;
}

static void network_poll(void *context)
{
    (void)context;
    do {
        x86_poll_net();
    } while (network_worker_pause());
}

void x86_shared_boot(const struct block_device *device, const struct partition_id *id, const struct memory_range *arena)
{
    boot_disk = *device;
    ram = *arena;
    started = timer_ticks();
    enum fs_result mount = id->scheme ? vfs_mount_boot_id(device, id) : vfs_mount_boot(device);
    if (mount != FS_OK) { x86_fault_msg("FAIL: shared x86 boot volume.\n"); }
    enum fs_result data = vfs_mount_data(device);
    if (data == FS_OK && vfs_data_v7() && device->write && device->flush && vfs_data_enable_writes(false) != FS_OK) {
        x86_fault_msg("FAIL: shared x86 OurFS write enable.\n");
    }
    const bool network = x86_network_start() != NULL;
    timer_ready = true;
    x86_arm_periodic_timer();
    __asm__ volatile("sti" ::: "memory");
    if (network && !network_worker_start(network_poll, NULL)) { x86_fault_msg("FAIL: shared x86 network worker.\n"); }
    namespace_init("qemu-x86_64");
    process_setup(0);
    x86_this_cpu()->user_exception = user_exception;
    x86_console_print("OurOS: x86_64 shared process, syscall and VFS core\n");
    if (process_shell()) { x86_fault_msg("FAIL: shared x86 shell.\n"); }
    (void)irq_save();
    x86_this_cpu()->user_exception = NULL;
    fp_access(true);
    if ((network && !network_worker_stop()) || (data == FS_OK && device->write && vfs_data_sync() != FS_OK)) {
        x86_fault_msg("FAIL: shared x86 shutdown.\n");
    }
}
