#include "platform_boot.h"
#include "block.h"
#include "console.h"
#include "irq.h"
#include "network_worker.h"
#include "platform_health.h"
#include "reboot.h"
#include "security_audit.h"
#include "smp.h"
#include "vfs.h"
#include "cpu.h"
#include "process.h"
#include "framebuffer.h"
#include "app_args.h"

struct reset_operation {
    const struct reset_target *target;
    bool poweroff;
};
static void request_reset(void *context)
{
    const struct reset_operation *operation = context;
    uart_drain();
    uint64_t flags = irq_save();
    reset_request(operation->target, operation->poweroff);
    irq_restore(flags);
}

static void cancel_wake(uintptr_t mailbox)
{
    if (!mailbox) { return; }
    console_write(platform_rtc_wake_cancel(mailbox) ? "RTC wake cancelled.\n" : "RTC wake cancellation unverified.\n");
}

static void system_power_transition(const char *board, uintptr_t dtb, bool poweroff, uint32_t wake_seconds, bool trial)
{
    const char *name = poweroff ? "Poweroff" : "Reboot";
    struct reset_target target;
    if (!reset_discover(board, (const void *)dtb, 0x200000, &target)) {
        console_write(name);
        console_write(" refused: no supported reset method in the device tree.\n");
        return;
    }
    if (wake_seconds && target.method != RESET_BCM2712) {
        console_write("Poweroff wake requires a Raspberry Pi 5.\n");
        return;
    }
#ifdef OUROS_PI5
    if (trial && (target.method != RESET_BCM2712 || !storage_trial_ready())) {
#else
    if (trial) {
#endif
        console_write("Tryboot refused: no pending release on the active Pi boot medium.\n");
        return;
    }
    if (!network_worker_stop()) {
        console_write("Power transition refused: network worker active.\n");
        return;
    }
    /* The monitor owns the foreground. Filesystem and block operations finish
     * synchronously, and neither the timer nor the probe starts storage I/O. */
    if (vfs_data_mounted()) {
        if (!audit_flush()) { console_write("Audit log pending or unavailable.\n"); }
        enum fs_result sync = vfs_data_sync();
        if (sync != FS_OK) {
            console_write(name);
            console_write(" refused: /data flush failed: ");
            console_write(ramfs_error(sync));
            console_write("\n");
            return;
        }
    }
    if (vfs_removable_mounted() && vfs_removable_unmount() != FS_OK) {
        console_write("Power transition refused: secondary volume busy or flush failed.\n");
        return;
    }
    uintptr_t mailbox = 0;
    if (wake_seconds) {
        if (!smp_shutdown()) {
            console_write("Poweroff refused: secondary CPU shutdown unverified.\n");
            return;
        }
        /* Arm after the potentially long flush and CPU stop. A rejected
         * alarm still leaves the storage controller available. */
        mailbox = platform_rtc_wake_arm((const void *)dtb, wake_seconds);
        if (!mailbox) {
            console_write("Poweroff refused: RTC wake alarm unverified.\n");
            return;
        }
    }
    if (trial && !storage_trial_arm()) {
        console_write("Tryboot refused: could not persist the trial request.\n");
        return;
    }
    enum block_result stopped = platform_storage_quiesce();
    if (stopped != BLOCK_OK) {
        console_write(name);
        console_write(" refused: storage quiesce failed: ");
        console_write(block_error(stopped));
        console_write("\n");
        cancel_wake(mailbox);
        return;
    }
    if (!wake_seconds) { (void)smp_shutdown(); }
    if (trial && !platform_tryboot_request((const void *)dtb)) {
        console_write("Tryboot refused: firmware flag readback failed. Storage is quiesced.\n");
        return;
    }
    if (trial) { console_write("Firmware tryboot flag armed.\n"); }
    console_write(name);
    console_write(": storage synchronized and idle. ");
    console_write(poweroff ? "Halt via " : "Reset via ");
    console_write(
        target.method == RESET_BCM2712        ? "BCM2712 watchdog.\n"
            : target.method == RESET_PSCI_HVC ? "PSCI HVC.\n"
                                              : "PSCI SMC.\n");
    struct reset_operation operation = {&target, poweroff};
    if (poweroff) {
        platform_shutdown(console_write, request_reset, &operation);
    } else {
        request_reset(&operation);
    }
    cancel_wake(mailbox);
    console_write(name);
    console_write(": reset request returned. Storage is quiesced.\n");
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool system_power_command(const char *line, const char *board, uintptr_t dtb)
{
    const char *prefix = "suspend ", *args = line;
    while (*prefix && *prefix == *args) {
        ++prefix;
        ++args;
    }
    if (!*prefix) {
        unsigned seconds;
        if (!app_args_uint(args, 60, &seconds) || !seconds || !irq_timer_running()) {
            console_write("Usage: suspend 1..60 (requires periodic timer)\n");
            return true;
        }
        if (vfs_data_mounted() && vfs_data_sync() != FS_OK) {
            console_write("Suspend refused: data sync failed.\n");
            return true;
        }
        console_write("Cooperative suspend: timer or console input wakes; devices retained.\n");
        uint64_t deadline = timer_ticks() + seconds * timer_frequency();
        bool input = false;
        while (timer_ticks() < deadline) {
            irq_run_deferred();
            network_worker_service();
            process_service_step();
            if (console_getc() != CONSOLE_NO_INPUT) {
                input = true;
                break;
            }
            uint64_t flags = irq_save();
            irq_idle_wait(flags, deadline, true);
            irq_restore(flags);
        }
        framebuffer_console_refresh();
        framebuffer_present();
        console_write(input ? "Cooperative resume: input wake.\n" : "Cooperative resume: timer wake.\n");
        return true;
    }
    if (same(line, "reboot") || same(line, "poweroff")) {
        system_power_transition(board, dtb, line[0] == 'p', 0, false);
        return true;
    }
    if (same(line, "reboot tryboot")) {
        system_power_transition(board, dtb, false, 0, true);
        return true;
    }
    for (const char *prefix = "poweroff wake"; *prefix; ++prefix) {
        if (*line++ != *prefix) { return false; }
    }
    if (*line && *line != ' ') { return false; }
    if (*line) { ++line; }
    uint64_t seconds = 0;
    while (*line >= '0' && *line <= '9') {
        seconds = seconds * 10 + (unsigned)(*line++ - '0');
        if (seconds > UINT32_MAX) { break; }
    }
    /* Leave time for storage quiesce and for firmware to enter standby. */
    if (*line || seconds < 10 || seconds > UINT32_MAX) {
        console_write("Usage: poweroff wake <seconds, minimum 10>\n");
    } else {
        system_power_transition(board, dtb, true, (uint32_t)seconds, false);
    }
    return true;
}
