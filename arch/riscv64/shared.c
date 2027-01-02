/* Boot-hart wiring for the RV64 build of the shared process and VFS core. */
#include "virt.h"
#include "block.h"
#include "console.h"
#include "cpu.h"
#include "crash.h"
#include "crypto_ce.h"
#include "debug_rsp.h"
#include "desktop_clipboard.h"
#include "exception.h"
#include "fb_desktop.h"
#include "flight.h"
#include "framebuffer.h"
#include "heap.h"
#include "irq.h"
#include "network_worker.h"
#include "ourhv.h"
#include "platform_boot.h"
#include "platform_health.h"
#include "process.h"
#include "qemu_peripherals.h"
#include "ramfs.h"
#include "smp.h"
#include "task.h"
#include "tick.h"
#include "trust_time.h"
#include "vfs.h"
#include "virtio_net.h"
#include "xhci_test.h"

static struct block_device disk;
static struct memory_range memory;
static struct tick_state periodic;
static uint64_t boot_ticks, compare, timer_irq;
static bool timer_ready, tickless;
unsigned flight_recording, flight_scripts;

void uart_putc(char c) { rv_write(&c, 1); }
int uart_getc(void)
{
    unsigned char c;
    return rv_console_poll(&c) ? c : -1;
}
uint64_t cpu_uptime_ticks(void) { return timer_ticks() - boot_ticks; }

static void timer_set(uint64_t at)
{
    if (rv_sbi(0x54494d45, 0, at, 0, 0)) { rv_fail("SBI set timer"); }
}

static void program_compare(void)
{
    uint64_t at = tickless ? UINT64_MAX : periodic.deadline;
    if (compare && compare < at) { at = compare; }
    timer_set(at);
}

void irq_process_deadline(uint64_t deadline)
{
    tickless = false;
    compare = deadline;
    program_compare();
}

void irq_process_tickless(uint64_t deadline)
{
    tickless = deadline != 0;
    compare = deadline;
    program_compare();
}

bool irq_timer_running(void) { return timer_ready; }
bool irq_console_interrupts(void) { return true; }
uint64_t irq_timer_delivered(void) { return periodic.delivered; }
uint64_t irq_timer_interrupts(void) { return timer_irq; }

struct irq_counters irq_read_counters(void)
{
    uint64_t flags = irq_save();
    struct irq_counters result = {
        .delivered = periodic.delivered, .skipped = periodic.late, .timer_running = timer_ready};
    irq_restore(flags);
    return result;
}

unsigned rv_shared_timer_interrupt(void)
{
    ++timer_irq;
    if (!timer_ready) {
        timer_set(UINT64_MAX);
        return 0;
    }
    uint64_t now = timer_ticks();
    unsigned events = 0;
    if (compare && now >= compare) {
        compare = 0;
        events |= IRQ_PROCESS_DEADLINE;
    }
    enum tick_result tick = tickless ? tick_suppress(&periodic, now) : tick_advance(&periodic, now);
    if (tick == TICK_OK && !tickless) { events |= IRQ_PERIODIC_TICK; }
    if (tick == TICK_INVALID || tick == TICK_OVERFLOW) { rv_fail("RV64 periodic timer"); }
    program_compare();
    return events;
}

void irq_idle_wait(uint64_t saved, uint64_t deadline, bool poll)
{
    if (ARCH_IRQ_MASKED(saved)) { return; }
    if (poll && (!deadline || periodic.deadline < deadline)) { deadline = periodic.deadline; }
    rv_wait_irq(deadline ? deadline : UINT64_MAX);
    if (periodic.deadline <= timer_ticks() && tick_suppress(&periodic, timer_ticks()) != TICK_OK) {
        rv_fail("RV64 idle timer");
    }
    program_compare();
}

void irq_fatal_stop(void) { rv_fail("shared IRQ stop"); }
void exception_dispatch_handoff(bool dispatch) { (void)dispatch; }

/* Context switches and invalidations currently flush the whole TLB. */
unsigned mmu_asid_bits(void) { return 8; }
bool mmu_dma_compatible(void) { return mmu_enabled() && memory.size; }
static bool range_contains(uint64_t first, uint64_t bytes, uint64_t p, size_t n)
{ return n && p >= first && n <= bytes && p - first <= bytes - n; }

bool mmu_dma_buffer(uint64_t p, size_t n)
{
    if (range_contains(memory.base, memory.size, p, n)) { return true; }
    for (unsigned i = 0; i < TASK_STACK_COUNT; ++i) {
        if (range_contains((uintptr_t)task_stacks[i] + TASK_GUARD_BYTES, TASK_STACK_BYTES, p, n)) { return true; }
    }
    return false;
}
bool mmu_user_page(uint64_t p)
{ return !(p & (PAGE_SIZE - 1)) && range_contains(memory.base, memory.size, p, PAGE_SIZE); }

/* This build qualifies the shared process runtime on the boot hart. */
unsigned smp_current_slot(void) { return 0; }
unsigned smp_user_workers(unsigned *mask)
{
    *mask = 0;
    return 0;
}
struct smp_worker_counts smp_count_workers(void) { return (struct smp_worker_counts){0}; }
bool smp_set_cpu_online(unsigned slot, bool up, bool *routed)
{
    if (routed) { *routed = slot == 0 && up; }
    return slot == 0 && up;
}
unsigned smp_park_io_worker(unsigned mask, unsigned sequence)
{
    (void)mask;
    (void)sequence;
    return 0;
}
bool smp_resume_io_worker(unsigned slot)
{
    (void)slot;
    return false;
}
void smp_user_cut(uint64_t at) { (void)at; }
void smp_user_kick(void) {}
void smp_user_round(
    struct smp_user_slice *s, unsigned mask, uint64_t root, const struct smp_user_slice *boot, void (*run)(void *),
    void *ctx)
{
    (void)s;
    (void)mask;
    (void)root;
    (void)boot;
    (void)run;
    (void)ctx;
    rv_fail("shared SMP lanes not configured");
}

bool arch_kernel_stack_alloc(uint64_t *top)
{
    *top = 0;
    return false;
}
void arch_kernel_stack_free(uint64_t top)
{
    if (top) { rv_fail("unknown kernel stack"); }
}
unsigned arch_kernel_stack_pages(uint64_t top)
{
    (void)top;
    return 0;
}
void arch_kernel_stack_select(uint64_t top)
{
    if (top) { rv_fail("unknown kernel stack"); }
}
void arch_kernel_park(struct task_context *save)
{
    (void)save;
    rv_fail("kernel park without private stacks");
}
void arch_kernel_resume(const struct task_context *next)
{
    (void)next;
    rv_fail("kernel resume without private stacks");
}

/* These optional devices have no binding to the shared runtime on RV64. */
void arch_debug_program(bool step, uint64_t watch)
{
    (void)step;
    (void)watch;
}
bool arch_debug_watch_available(void) { return false; }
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
bool storage_boot_device(struct block_device *out)
{
    if (!disk.read || !out) { return false; }
    *out = disk;
    return true;
}
unsigned storage_boot_partition(void) { return vfs_boot_mounted() ? 1 : 0; }
unsigned storage_trial_partition(void) { return 0; }
void platform_storage_info(void)
{ console_write(disk.read ? "RV64 VirtIO block attached.\n" : "RV64 VirtIO block unavailable.\n"); }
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
void qemu_audio_service(void) {}
void platform_health_service(bool poll) { (void)poll; }
void ourhv_close_owner(uint64_t owner) { (void)owner; }
void framebuffer_console_putc(char c) { (void)c; }
void framebuffer_console_vt_putc(unsigned vt, char c)
{
    (void)vt;
    (void)c;
}
void framebuffer_console_vt_clear(unsigned vt) { (void)vt; }
void framebuffer_console_clear_outputs(void) {}
void framebuffer_console_vts_select(unsigned vt) { (void)vt; }
bool framebuffer_console_size(unsigned *columns, unsigned *rows)
{
    (void)columns;
    (void)rows;
    return false;
}
void framebuffer_service(void) {}
void fb_desktop_canvas_release(uint64_t owner) { (void)owner; }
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
int xhci_keyboard_getc(void) { return -1; }
bool xhci_pointer_get(struct usb_pointer_event *event)
{
    (void)event;
    return false;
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
        rv_net_poll();
    } while (network_worker_pause_until(rv_net_deadline));
}

void rv_shared_boot(const struct platform_boot *handoff, const struct memory_range *arena)
{
    boot_ticks = timer_ticks();
    memory = *arena;
    struct memory_map map = {.ram = {*arena}, .ram_count = 1};
    uint64_t work;
    if (!memory_claim_pmm(&map, &work) ||
        !pages_init(&map, (void *)(uintptr_t)work, memory_pmm_workspace_bytes(&map)) || !heap_init() ||
        ramfs_init("qemu-rv64") != FS_OK || !platform_storage_attach(&disk, (uintptr_t)handoff->table.base) ||
        vfs_mount_boot(&disk) != FS_OK) {
        rv_fail("shared boot setup");
    }
    enum fs_result data = vfs_mount_data(&disk);
    if (data != FS_OK && data != FS_NOT_FOUND && data != FS_UNSUPPORTED) { rv_fail("shared /data mount"); }
    if (data == FS_OK && disk.write && disk.flush && vfs_data_v7() && vfs_data_enable_writes(false) != FS_OK) {
        rv_fail("shared /data write enable");
    }
    if (!tick_init(timer_frequency(), 100, timer_ticks(), &periodic)) { rv_fail("shared tick initialization"); }
    uint64_t flags = irq_save();
    timer_ready = true;
    program_compare();
    irq_restore(flags);
    uint64_t now = rv_utc_seconds();
    if (now) { (void)system_utc_set(now, true); }
    bool network = rv_net_start();
    if (network && !network_worker_start(network_poll, NULL)) { rv_fail("RV64 VirtIO network worker"); }
    process_setup((uintptr_t)handoff->table.base);
    rv_print("OurOS: RV64 shared process, syscall and VFS core\n");
    if (process_shell()) { rv_fail("shared RV64 shell"); }
    if (network && (!network_worker_stop() || !rv_net_stop())) { rv_fail("shared RV64 network shutdown"); }
    if ((vfs_data_mounted() && disk.write && vfs_data_sync() != FS_OK) || platform_storage_quiesce() != BLOCK_OK) {
        rv_fail("shared RV64 storage shutdown");
    }
}
