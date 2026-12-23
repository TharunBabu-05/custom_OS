#include <stdio.h>
#include <string.h>
#include "host_assert.h"
#include "block.h"
#include "console.h"
#include "cpu.h"
#include "framebuffer.h"
#include "dt_property.h"
#include "irq.h"
#include "network_worker.h"
#include "platform_health.h"
#include "process.h"
#include "reboot.h"
#include "security_audit.h"
#include "smp.h"
#include "vfs.h"

static char calls[16], message[256];
static unsigned count;
static bool mounted, removable_mounted, requested_poweroff;
static bool network_ok = true, workers_ok = true, arm_ok = true, cancel_ok = true, audit_ok = true;
static enum fs_result flush_result;
static enum block_result stop_result;
static struct reset_target requested;
static bool timer_running, input_ready;
static uint64_t ticks;

static void record(char step)
{
    assert(count + 1 < sizeof(calls));
    calls[count++] = step;
    calls[count] = '\0';
}
bool vfs_data_mounted(void)
{
    record('m');
    return mounted;
}
bool audit_flush(void)
{
    record('l');
    return audit_ok;
}
enum fs_result vfs_data_sync(void)
{
    record('f');
    return flush_result;
}
bool vfs_removable_mounted(void) { return removable_mounted; }
enum fs_result vfs_removable_unmount(void)
{
    record('v');
    return flush_result;
}
bool storage_trial_ready(void) { return false; }
bool storage_trial_arm(void) { return false; }
enum block_result platform_storage_quiesce(void)
{
    record('q');
    return stop_result;
}
bool smp_shutdown(void)
{
    record('s');
    return workers_ok;
}
bool network_worker_stop(void)
{
    record('n');
    return network_ok;
}
uintptr_t platform_rtc_wake_arm(const void *dtb, uint32_t seconds)
{
    assert(dtb && seconds == 120);
    record('a');
    return arm_ok ? 0x107c013880ULL : 0;
}
bool platform_rtc_wake_cancel(uintptr_t base)
{
    assert(base == 0x107c013880ULL);
    record('c');
    return cancel_ok;
}
const char *ramfs_error(enum fs_result result) { return result == FS_BUSY ? "busy" : "I/O error"; }
const char *block_error(enum block_result result)
{
    assert(result == BLOCK_TIMEOUT);
    return "timeout";
}
void console_write(const char *text)
{
    assert(strlen(message) + strlen(text) < sizeof(message));
    strcat(message, text);
}
void uart_drain(void) { record('d'); }
uint64_t irq_save(void)
{
    record('i');
    return 0xc0;
}
void irq_restore(uint64_t state)
{
    assert(state == 0xc0);
    record('u');
}
bool irq_timer_running(void) { return timer_running; }
uint64_t timer_ticks(void) { return ticks; }
uint64_t timer_frequency(void) { return 100; }
void irq_run_deferred(void) { record('e'); }
void network_worker_service(void) { record('N'); }
void process_service_step(void) { record('p'); }
int console_getc(void) { return input_ready ? 'x' : CONSOLE_NO_INPUT; }
void irq_idle_wait(uint64_t saved, uint64_t deadline, bool poll)
{
    assert(saved == 0xc0 && poll && deadline > ticks);
    ticks = deadline;
    record('w');
}
void framebuffer_console_refresh(void) { record('F'); }
void framebuffer_present(void) { record('P'); }
void reset_request(const struct reset_target *target, bool poweroff)
{
    record('r');
    requested = *target;
    requested_poweroff = poweroff;
}

static void
run(const char *board, const void *dtb, const char *command, bool has_data, enum fs_result flush,
    enum block_result stop, const char *order, const char *feedback)
{
    mounted = has_data;
    flush_result = flush;
    stop_result = stop;
    count = 0;
    calls[0] = message[0] = '\0';
    assert(system_power_command(command, board, (uintptr_t)dtb));
    assert(!strcmp(order, calls) && strstr(message, feedback));
}
static void wake_cases(const char *board, const void *dtb, enum reset_method method)
{
    const char *wake = "poweroff wake 120";
    run(board, dtb, "poweroff wake", true, FS_OK, BLOCK_OK, "", "Usage:");
    run(board, dtb, "poweroff wake 9", true, FS_OK, BLOCK_OK, "", "Usage:");
    run(board, dtb, "poweroff wake 4294967296", true, FS_OK, BLOCK_OK, "", "Usage:");
    run(board, dtb, "poweroff wake 120 extra", true, FS_OK, BLOCK_OK, "", "Usage:");
    assert(!system_power_command("poweroff watcher", board, (uintptr_t)dtb));
    if (method != RESET_BCM2712) {
        run(board, dtb, wake, true, FS_OK, BLOCK_OK, "", "Poweroff wake requires a Raspberry Pi 5.");
        return;
    }
    network_ok = false;
    run(board, dtb, wake, true, FS_OK, BLOCK_OK, "n", "network worker active");
    network_ok = true;
    run(board, dtb, wake, true, FS_IO, BLOCK_OK, "nmlf", "/data flush failed");
    workers_ok = false;
    run(board, dtb, wake, true, FS_OK, BLOCK_OK, "nmlfs", "secondary CPU shutdown unverified");
    workers_ok = true;
    arm_ok = false;
    run(board, dtb, wake, true, FS_OK, BLOCK_OK, "nmlfsa", "RTC wake alarm unverified");
    arm_ok = true;
    run(board, dtb, wake, true, FS_OK, BLOCK_TIMEOUT, "nmlfsaqc", "RTC wake cancelled.");
    assert(strstr(message, "storage quiesce failed"));
    cancel_ok = false;
    run(board, dtb, wake, true, FS_OK, BLOCK_TIMEOUT, "nmlfsaqc", "RTC wake cancellation unverified.");
    cancel_ok = true;
    run(board, dtb, wake, true, FS_OK, BLOCK_OK, "nmlfsaqdiruc", "Halt via BCM2712 watchdog.");
    assert(requested_poweroff && requested.method == RESET_BCM2712 && strstr(message, "RTC wake cancelled."));
}
static unsigned char *load(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long size = ftell(file);
    assert(size > 0 && size <= 0x200000 && !fseek(file, 0, SEEK_SET));
    unsigned char *data = calloc(1, 0x200000);
    assert(data && fread(data, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    *length = (size_t)size;
    return data;
}
static void target(const char *file, const char *board, enum reset_method method)
{
    size_t bytes;
    unsigned char *dtb = load(file, &bytes);
    struct reset_target found;
    assert(reset_discover(board, dtb, bytes, &found) && found.method == method);
    assert(found.registers == (method == RESET_BCM2712 ? 0x107d200000ULL : 0));
    assert(!reset_discover(board, dtb, 32, &found));
    for (unsigned off = 0; off < 2; ++off) {
        const char *command = off ? "poweroff" : "reboot";
        run(board, dtb, command, true, FS_OK, BLOCK_OK, "nmlfqsdiru", off ? "Halt via " : "Reset via ");
        assert(requested.method == method && requested.registers == found.registers && requested_poweroff == (bool)off);
        run(board, dtb, command, false, FS_IO, BLOCK_OK, "nmqsdiru", "reset request returned");
        run(board, dtb, command, true, FS_IO, BLOCK_OK, "nmlf", "/data flush failed: I/O error");
        run(board, dtb, command, true, FS_BUSY, BLOCK_OK, "nmlf", "/data flush failed: busy");
        run(board, dtb, command, true, FS_OK, BLOCK_TIMEOUT, "nmlfq", "storage quiesce failed: timeout");
        run("unsupported", dtb, command, true, FS_OK, BLOCK_OK, "", "no supported reset method");
    }
    audit_ok = false;
    run(board, dtb, "reboot", true, FS_OK, BLOCK_OK, "nmlfqsdiru", "Audit log pending or unavailable.");
    audit_ok = true;
    removable_mounted = true;
    run(board, dtb, "reboot", true, FS_OK, BLOCK_OK, "nmlfvqsdiru", "Reset via ");
    run(board, dtb, "reboot", false, FS_BUSY, BLOCK_OK, "nmv", "secondary volume busy or flush failed");
    removable_mounted = false;
    wake_cases(board, dtb, method);
    const unsigned char *property;
    uint32_t size;
    const char *node = method == RESET_BCM2712 ? "/soc@107c000000/watchdog@7d200000" : "/psci";
    assert(dt_property(dtb, bytes, node, method == RESET_BCM2712 ? "reg" : "method", &property, &size) && size);
    dtb[property - dtb] ^= 1;
    assert(!reset_discover(board, dtb, bytes, &found));
    run(board, dtb, "reboot", true, FS_OK, BLOCK_OK, "", "no supported reset method");
    free(dtb);
}
int main(int argc, char **argv)
{
    assert(argc == 4);
    target(argv[1], "rpi5-header", RESET_BCM2712);
    target(argv[2], "qemu_virt", RESET_PSCI_HVC);
    target(argv[3], "qemu_virt", RESET_PSCI_SMC);
    run("qemu_virt", NULL, "suspend 1", true, FS_OK, BLOCK_OK, "", "Usage:");
    timer_running = true;
    run("qemu_virt", NULL, "suspend 61", true, FS_OK, BLOCK_OK, "", "Usage:");
    run("qemu_virt", NULL, "suspend 1", true, FS_IO, BLOCK_OK, "mf", "data sync failed");
    run("qemu_virt", NULL, "suspend 1", true, FS_OK, BLOCK_OK, "mfeNpiwuFP", "timer wake");
    input_ready = true;
    run("qemu_virt", NULL, "suspend 1", true, FS_OK, BLOCK_OK, "mfeNpFP", "input wake");
    puts(
        "PASS: Pi watchdog and PSCI validation, reboot and poweroff ordering, no-mount path, and refusal on busy, failed flush or failed quiesce.");
    puts("PASS: RTC wake command, validation before shutdown, verified alarm ordering, and cancellation on failure.");
    puts(
        "PASS: cooperative suspend argument validation, failed flush refusal, timer and input wake, and refresh ordering.");
}
