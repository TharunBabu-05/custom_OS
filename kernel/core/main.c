#include "virtio_mmio.h"
#include "secmon_kernel.h"
#include "kcov.h"
#include "platform_boot.h"
#include "fb_desktop.h"
#include "board.h"
#include "ouros-build.h"
#include "attest.h"
#include "keyring.h"
#include "security_audit.h"
#include "maintenance.h"
#include "console.h"
#include "terminal.h"
#include "dt_property.h"
#include "dt_resources.h"
#include "resources.h"
#include "rp1_probe.h"
#include "rp1_dma_test.h"
#include "cpu.h"
#include "cpu_idle.h"
#include "virtio_balloon.h"
#include "flight.h"
#include "arm_platform.h"
#include "memory.h"
#include "page_swap.h"
#include "hardening.h"
#include "ro_after_init.h"
#ifdef OUROS_DEBUG_MEMORY
void hardening_probe(volatile unsigned char *object, unsigned offset) { object[offset] = 23; }

unsigned hardening_canary_probe(void)
{
    volatile unsigned char local[16] = {1};
    uint64_t *guard;
    __asm__ volatile("mrs %0,tpidrro_el0" : "=r"(guard));
    *guard ^= 1;
    return local[0];
}
#endif
#include "heap.h"
#include "mmu.h"
#include "exception.h"
#include "irq.h"
#include "task.h"
#include "ktest.h"
#include "kfile.h"
#include "namespace.h"
#include "process.h"
#include "ramfs.h"
#include "reboot.h"
#include "smp.h"
#include "block.h"
#include "usb.h"
#include "crypto.h"
#include "p256.h"
#include "sae_h2e.h"
#include "sae_session.h"
#include "rng200.h"
#include "wpa_keys.h"
#include "network_worker.h"
#include "tcp.h"
#include "trust_time.h"
#include "sntp.h"
#include "ntp_client.h"
#include "fault_inject.h"
#include "accounts.h"
#include "framebuffer.h"
#include "xhci_test.h"
#include "platform_health.h"
#include "pi5_pcie.h"
#include "crash.h"
#include "lockup.h"
#include "installer.h"
#include "iso9660.h"
#include "foreign_commands.h"
#include "gpio.h"
#include "rp1_bus.h"
#include "sdhci.h"
#include "watchdog.h"
#include "bt_hci.h"
#include "media.h"
#include "speculation.h"
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "virtio_net.h"
#include "qemu_peripherals.h"
#include "qemu_pci.h"
#include "smmuv3.h"
#include "virtio_rng.h"
#include "debug_rsp.h"
#include "ourhv.h"
#include "virtio_9p.h"
#include "virtio_gpu.h"
#endif
static struct board_info board __ro_after_init;
static bool console_ready;
static uint64_t boot_ticks;
static uint64_t boot_entry_ticks;
static struct boot_checkpoint {
    const char *name;
    uint64_t elapsed;
    bool ok;
} boot_checkpoints[12];
static unsigned boot_checkpoint_count;
static bool board_timer_probe(void)
{
    if (!irq_ensure_periodic()) { return false; }
    uint64_t start = timer_ticks(), initial = irq_timer_delivered(), limit = timer_frequency() / 2;
    while (timer_ticks() - start < limit) {
        if (irq_timer_delivered() != initial) { return true; }
    }
    return false;
}

static enum platform_result board_ipi_probe(void)
{
    if (!smp_count_workers().ready) { return PLATFORM_SKIP; }
    return smp_probe_ipi() ? PLATFORM_PASS : PLATFORM_FAIL;
}

static const struct platform_ops board_ops = {timer_ticks, board_timer_probe, mmu_test_permissions, board_ipi_probe, 0};

uint64_t cpu_uptime_ticks(void) { return timer_ticks() - boot_ticks; }
static unsigned long entry_el __ro_after_init;
static uintptr_t firmware_dtb __ro_after_init;
void kernel_main(uintptr_t dtb, unsigned long boot_el);
void exception_fatal(unsigned long vector, unsigned long esr, unsigned long elr, unsigned long far);
static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* line is prefix followed by a decimal number that fits in 32 bits. */
static bool prefixed_number(const char *line, const char *prefix, unsigned *value)
{
    while (*prefix && *line == *prefix) {
        ++line;
        ++prefix;
    }
    if (*prefix || !*line) { return false; }
    uint64_t n = 0;
    for (; *line >= '0' && *line <= '9' && n <= UINT32_MAX; ++line) { n = n * 10 + (unsigned)(*line - '0'); }
    if (*line || n > UINT32_MAX) { return false; }
    *value = (unsigned)n;
    return true;
}
void exception_fatal(unsigned long vector, unsigned long esr, unsigned long elr, unsigned long far)
{
    irq_fatal_stop();
    if (console_ready) {
        console_write("\nFATAL exception vector=");
        console_u64(vector);
        console_write(" ESR=");
        console_hex(esr);
        console_write(" ELR=");
        console_hex(elr);
        console_write(" FAR=");
        console_hex(far);
        console_write("\nCPU halted.\n");
    }
    cpu_halt();
}
void exception_frame_fatal(const struct exception_frame *frame)
{
    if (console_ready) {
        console_write("\nException class: ");
        unsigned kind = (unsigned)frame->vector & 3;
        console_write(kind == 0 ? exception_class(frame->esr) : kind == 1 ? "IRQ" : kind == 2 ? "FIQ" : "SError");
        console_write(" SPSR=");
        console_hex(frame->spsr);
        console_write(" SP=");
        console_hex((uintptr_t)frame + sizeof(*frame));
        console_write("\n");
        for (unsigned i = 0; i < 31; ++i) {
            console_write("x");
            console_u64(i);
            console_write("=");
            console_hex(frame->x[i]);
            console_write(i % 4 == 3 ? "\n" : " ");
        }
        console_write("\n");
        crash_kernel(frame);
    }
    exception_fatal(frame->vector, frame->esr, frame->elr, frame->far);
}
/* Known-answer self-test commands exist only in the diagnostic kernel
 * profile (OUROS_SELFTESTS); release kernels leave these fixtures out. */
#ifdef OUROS_SELFTESTS
static bool math_command(const char *line)
{
    static const struct {
        const char *name, *force, *description, *pass;
        bool (*run)(void);
    } tests[] = {
        {"p256test", "p256test force", "P-256 public vectors",
         "PASS: P-256 RFC5903 public/shared points, scalar boundaries and group identities.\n", p256_selftest},
        {"h2etest", "h2etest force", "SAE H2E public fixtures",
         "PASS: SAE H2E group-19 mapping, password token and MAC-bound password element.\n", sae_h2e_selftest},
        {"saetest", "saetest force", "in-memory SAE public exchange",
         "PASS: SAE commit/confirm, key derivation, bad-confirm rejection and gated key export.\n",
         sae_session_selftest}};
    static unsigned char results[3];
    for (unsigned i = 0; i < 3; ++i) {
        bool force = equal(line, tests[i].force);
        if (!force && !equal(line, tests[i].name)) { continue; }
        if (results[i] && !force) {
            console_write("Cached self-test result from this boot; append ' force' to rerun.\n");
        } else {
            console_write("Testing ");
            console_write(tests[i].description);
            console_write("; this can take minutes with caches off. Wait for the prompt.\n");
            uint64_t start = timer_ticks();
            results[i] = tests[i].run() ? 1 : 2;
            uint64_t elapsed = timer_ticks() - start, hz = timer_frequency();
            console_write("Self-test elapsed_seconds=");
            console_u64(hz ? elapsed / hz : 0);
            console_write("\n");
        }
        console_write(
            results[i] == 1 ? tests[i].pass : "FAIL: math self-test; authentication must stay unavailable.\n");
        console_write("Public fixtures only; no hotspot credentials, radio exchange or network connection.\n");
        return true;
    }
    if (equal(line, "keytest")) {
        console_write(
            wpa_keys_selftest()
                ? "PASS: AES-128, CMAC, key unwrap, SAE PTK, offline M2/M4, key-data and M3-retry known-answer tests.\n"
                : "FAIL: WPA key primitives; live handshake unavailable.\n");
        console_write("Public fixtures only; no key installation or EAPOL transmission.\n");
        return true;
    }
    return false;
}
#else
static bool math_command(const char *line)
{
    static const char *const names[] = {"p256test", "h2etest", "saetest", "keytest"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (equal(line, names[i])) {
            console_write("Self-tests are not built into this release kernel.\n");
            return true;
        }
    }
    return false;
}
#endif
/* Require one exact setting even if firmware appended other boot args.
 * A null value asks whether the key appears at all; malformed arguments
 * count as present so that a caller's default never overrides them. */
static bool boot_requested(uintptr_t dtb, const char *key, const char *value)
{
    const unsigned char *args;
    uint32_t length;
    if (!dtb || !dt_property((const void *)dtb, 0x200000, "/chosen", "bootargs", &args, &length) || !length) {
        return false;
    }
    if (args[length - 1] != 0) { return !value; }
    bool selected = false;
    uint32_t pos = 0;
    while (pos < length - 1) {
        unsigned char c = args[pos];
        if (c == ' ' || c == '\t') {
            ++pos;
            continue;
        }
        uint32_t first = pos;
        while (pos < length - 1 && args[pos] != ' ' && args[pos] != '\t') {
            if (!args[pos]) { return !value; }
            ++pos;
        }
        uint32_t n = pos - first;
        uint32_t prefix = 0;
        while (prefix < n && key[prefix] && args[first + prefix] == (unsigned char)key[prefix]) { ++prefix; }
        if (key[prefix]) { continue; }
        if (!value) { return true; }
        uint32_t matched = 0;
        while (prefix + matched < n && value[matched] &&
               args[first + prefix + matched] == (unsigned char)value[matched]) {
            ++matched;
        }
        if (selected || value[matched] || prefix + matched != n) { return false; }
        selected = true;
    }
    return selected;
}
static bool cache_heap_pages(unsigned count, uint64_t *physical)
{ return page_pool_alloc(PAGE_POOL_HEAP, count, (struct memory_range){0, PMM_ADDRESS_LIMIT}, physical); }

static void boot_mark(const char *name, bool ok)
{
    if (boot_checkpoint_count == sizeof(boot_checkpoints) / sizeof(boot_checkpoints[0])) { return; }
    boot_checkpoints[boot_checkpoint_count++] = (struct boot_checkpoint){name, timer_ticks() - boot_entry_ticks, ok};
}

static void boot_stats(void)
{
    console_write("Boot timing origin=kernel_entry counter_hz=");
    console_u64(timer_frequency());
    console_write("\n");
    uint64_t previous = 0;
    for (unsigned i = 0; i < boot_checkpoint_count; ++i) {
        const struct boot_checkpoint *stage = &boot_checkpoints[i];
        console_write("Boot stage ");
        console_write(stage->name);
        console_write(" elapsed_ticks=");
        console_u64(stage->elapsed);
        console_write(" delta_ticks=");
        console_u64(stage->elapsed - previous);
        console_write(stage->ok ? " status=ok\n" : " status=failed\n");
        previous = stage->elapsed;
    }
}

static bool startup_prepare(bool record)
{
    bool ok = storage_mount_boot();
    if (record) { boot_mark("boot-mount", ok); }
    if (!ok) {
        console_write("Startup stopped at /boot.\n");
        return false;
    }
    ok = storage_mount_data();
    if (record) { boot_mark("data-mount", ok); }
    if (!ok) {
        console_write("Startup stopped at /data.\n");
        return false;
    }
    ok = mmu_ensure_enabled();
    if (record) { boot_mark("startup-mmu", ok); }
    if (!ok) {
        console_write("Startup stopped at MMU setup.\n");
        return false;
    }
    ok = irq_ensure_periodic();
    if (record) { boot_mark("timer", ok); }
    if (!ok) {
        console_write("Startup stopped at timer setup.\n");
        return false;
    }
    if (framebuffer_console_start()) { xhci_keyboard_enable(true, 0); }
    if (record) { boot_mark("shell-launch", true); }
    return true;
}

static const char boot_profile_path[] = "/data/boot-profile";
static const char *const boot_profiles[] = {"shell", "desktop", "rescue"};
static const unsigned boot_profile_lengths[] = {5, 7, 6};
static bool setup_disabled;
static bool setup_available(void);
static void first_boot_setup(void);

static unsigned boot_profile(void)
{
    char value[8] = {0};
    size_t bytes = 0;
    if (vfs_read(boot_profile_path, 0, value, sizeof(value), &bytes) == FS_OK && bytes < sizeof(value)) {
        for (unsigned i = 0; i < 3; ++i) {
            if (bytes == boot_profile_lengths[i] && equal(value, boot_profiles[i])) { return i; }
        }
    }
    return 0;
}

static bool boot_profile_command(const char *line)
{
    if (equal(line, "bootselect")) {
        console_write("Boot default: ");
        console_write(boot_profiles[boot_profile()]);
        console_write("\nUsage: bootselect shell|desktop|rescue (requires datawrite on)\n");
        return true;
    }
    for (unsigned i = 0; i < 3; ++i) {
        const char *arg = line;
        const char *prefix = "bootselect ";
        while (*prefix && *arg == *prefix) {
            ++arg;
            ++prefix;
        }
        if (*prefix || !equal(arg, boot_profiles[i])) { continue; }
        enum fs_result result = vfs_write(boot_profile_path, arg, boot_profile_lengths[i]);
        if (result == FS_OK) { result = vfs_data_sync(); }
        console_write(result == FS_OK ? "Boot default saved.\n" : ramfs_error(result));
        if (result != FS_OK) { console_write("\n"); }
        return true;
    }
    return false;
}

enum { STARTUP_JOBS = 8, STARTUP_BYTES = 2048 };
struct startup_job {
    struct app_args args;
    char name[16], dependency[16];
    bool critical, passed;
};

static bool startup_name(char **cursor, char out[16])
{
    char *p = *cursor;
    unsigned n = 0;
    while ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-') {
        if (n == 15) { return false; }
        out[n++] = *p++;
    }
    if (!n || *p != ' ') { return false; }
    out[n] = 0;
    do {
        ++p;
    } while (*p == ' ');
    *cursor = p;
    return true;
}

/* Validate the entire plan before starting any job. Dependencies name earlier jobs. */
static bool startup_jobs_parse(char *text, struct startup_job *jobs, unsigned *count)
{
    while (*text) {
        char *line = text;
        while (*text && *text != '\n') { ++text; }
        if (*text) { *text++ = 0; }
        unsigned length = 0;
        while (line[length]) { ++length; }
        if (length && line[length - 1] == '\r') { line[length - 1] = 0; }
        if (!*line || *line == '#') { continue; }
        if (*count == STARTUP_JOBS) { return false; }
        struct startup_job *job = &jobs[*count];
        char policy[16];
        if (!startup_name(&line, policy) || !startup_name(&line, job->name) || !startup_name(&line, job->dependency) ||
            !app_args_parse(line, &job->args) || equal(job->name, "-")) {
            return false;
        }
        job->critical = equal(policy, "critical");
        if (!job->critical && !equal(policy, "optional")) { return false; }
        const char *path = job->args.bytes, *prefix = "/boot/";
        while (*prefix && *path == *prefix) {
            ++path;
            ++prefix;
        }
        if (*prefix || !*path || *path == '.') { return false; }
        for (; *path; ++path) {
            if (*path == '/' || *path == '\\') { return false; }
        }
        bool found = equal(job->dependency, "-");
        for (unsigned i = 0; i < *count; ++i) {
            if (equal(job->name, jobs[i].name)) { return false; }
            if (equal(job->dependency, jobs[i].name)) { found = true; }
        }
        if (!found) { return false; }
        ++*count;
    }
    return true;
}

static bool startup_jobs(void)
{
    char text[STARTUP_BYTES + 1];
    size_t bytes = 0;
    enum fs_result read = vfs_read("/boot/STARTUP.CFG", 0, text, STARTUP_BYTES, &bytes);
    if (read == FS_NOT_FOUND) { return true; }
    if (read != FS_OK || bytes == STARTUP_BYTES) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        if (!text[i]) { return false; }
    }
    text[bytes] = 0;
    struct startup_job *jobs = kcalloc(STARTUP_JOBS, sizeof(*jobs));
    if (!jobs) { return false; }
    unsigned count = 0;
    bool ok = startup_jobs_parse(text, jobs, &count);
    if (!ok) { console_write("Startup plan invalid: check /boot/STARTUP.CFG.\n"); }
    for (unsigned i = 0; ok && i < count; ++i) {
        struct startup_job *job = &jobs[i];
        bool ready = equal(job->dependency, "-");
        for (unsigned j = 0; j < i; ++j) {
            if (equal(job->dependency, jobs[j].name)) {
                ready = jobs[j].passed;
                break;
            }
        }
        job->passed = ready && process_exec_timed(&job->args, 10) == 0;
        console_write("Startup job ");
        console_write(job->name);
        console_write(job->passed ? ": passed\n" : ready ? ": failed\n" : ": prerequisite failed\n");
        ok = job->passed || !job->critical;
    }
    (void)kfree(jobs);
    return ok;
}

/* QEMU startup profiles share routed workers. Pi firmware can opt in
 * explicitly while physical hotplug and boot qualification are pending. */
static bool startup_smp(void)
{
    bool enable = boot_requested(firmware_dtb, "ouros.smp=", "on");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    enable |= !boot_requested(firmware_dtb, "ouros.smp=", NULL);
#endif
    if (!enable) { return false; }
    (void)smp_command("smpstart", (const void *)firmware_dtb);
    struct smp_worker_counts counts = smp_count_workers();
    unsigned mask;
    if (counts.ready) { (void)smp_command("smpirq on", (const void *)firmware_dtb); }
    console_write(
        counts.ready && smp_user_workers(&mask) ? "Startup SMP: routed EL0 workers ready.\n"
                                                : "Startup SMP: boot CPU only.\n");
    return counts.ready || counts.parked || counts.faulted || counts.transitioning;
}

static void startup_smp_finish(bool started)
{
    if (started && !smp_shutdown()) { console_write("Startup SMP: worker cleanup unverified.\n"); }
}

static void startup(bool record, bool report)
{
    console_write("Starting serial shell from /boot/SHELL.ELF\n");
    bool ready = startup_prepare(record);
    if (!ready && record) { boot_mark("monitor-ready", true); }
    if (report) { boot_stats(); }
    if (!ready) { return; }
    unsigned profile = boot_profile();
    if (record) {
        bool setup = setup_available();
        console_write("Boot menu: 1 shell, 2 desktop, 3 rescue diagnostics");
        if (setup) { console_write(", 4 first-boot setup"); }
        console_write("; default=");
        console_write(boot_profiles[profile]);
        console_write(" (3 seconds)\n");
        uint64_t start = timer_ticks(), duration = timer_frequency() * 3;
        while (timer_ticks() - start < duration) {
            int key = console_getc();
            if (key >= '1' && key <= '3') {
                profile = (unsigned)(key - '1');
                break;
            }
            if (key == '4' && setup) {
                first_boot_setup();
                return;
            }
            if (key == 13 || key == 10) { break; }
        }
    }
    if (profile == 2) {
        console_write("Selected recovery diagnostics.\n");
        (void)storage_command("rescue menu");
        return;
    }
    bool started_workers = record && startup_smp();
    if (!startup_jobs()) {
        console_write("Startup recovery: inspect the failed job and /boot/STARTUP.CFG, or select rescue.\n");
        startup_smp_finish(started_workers);
        return;
    }
    if (profile == 1 && fb_desktop_start()) {
        console_write("Startup target: desktop.\n");
        xhci_desktop_input();
        (void)process_shell_desktop();
        fb_desktop_stop();
        framebuffer_console_refresh();
        startup_smp_finish(started_workers);
        return;
    }
    if (profile == 1) { console_write("Startup desktop unavailable; starting serial shell.\n"); }
    int status = process_shell();
    startup_smp_finish(started_workers);
    if (status != 0) { console_write("Startup shell could not run or ended unsuccessfully.\n"); }
}

/* An explicit firmware boot argument selects a bounded serial-only service.
 * The service binds the acquired primary address and cannot write user data. */
static void startup_server(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (storage_mount_boot() && mmu_ensure_enabled() && irq_ensure_periodic()) {
        bool started_workers = startup_smp();
        (void)qemu_network_command("qnet static 10.0.2.15");
        uint64_t start = timer_ticks(), limit = timer_frequency() * 15;
        struct tcp_link_info link = {0};
        while (network_worker_active() && timer_ticks() - start < limit) {
            irq_run_deferred();
            network_worker_service();
            if (tcp_link_info(NET_LINK_PRIMARY, &link) && link.online) {
                struct app_args args;
                struct process_service_limits limits = {
                    .permissions = UOS_ALLOW_NETWORK,
                    .bind_port = 7018,
                    .custom_retries = true,
                    .retries = 2,
                    .binding = {.family = 4, .interface = NET_LINK_PRIMARY}};
                for (unsigned i = 0; i < 4; ++i) { limits.binding.address[i] = link.address[i]; }
                if (app_args_parse("/boot/TCPSRV.ELF 7018 240", &args) &&
                    process_service_start_limited(&args, "headless-echo", NULL, &limits)) {
                    console_write("Headless server: primary-bound TCP fixture started. Serial monitor available.\n");
                    return;
                }
                break;
            }
        }
        (void)network_worker_stop();
        startup_smp_finish(started_workers);
    }
#endif
    console_write("Headless server startup failed; serial recovery available.\n");
}

/* ouros.startup=init (task 553): run the user-space init from /boot/INIT.ELF
 * with /boot/INIT.CFG, then fall back to the serial monitor. */
static void startup_init(void)
{
    struct app_args args;
    if (!storage_mount_boot() || !mmu_ensure_enabled() || !irq_ensure_periodic() ||
        !app_args_parse("/boot/INIT.ELF /boot/INIT.CFG", &args)) {
        console_write("Init startup unavailable; serial monitor available.\n");
        return;
    }
    bool started_workers = startup_smp();
    console_write("Starting user-space init from /boot/INIT.ELF\n");
    int code = process_boot_init(&args);
    startup_smp_finish(started_workers);
    console_write(
        code ? "Init failed; serial monitor available.\n" : "Init shut down cleanly; serial monitor available.\n");
}

/* Run once on an observed trial before starting the interactive shell. */
static bool trial_health(const char *board, uintptr_t dtb)
{
    if (!storage_mount_boot()) { return false; }
    if (!storage_trial_partition()) { return true; }
    console_write("Trial health: checking mounted storage and EL0 shell.\n");
    bool storage_ok = storage_mount_data() && vfs_data_v7() && vfs_data_v7_check() == FS_OK;
    struct app_args args;
    bool shell_ok = storage_ok && mmu_ensure_enabled() && irq_ensure_periodic() &&
        app_args_parse("/boot/SHELL.ELF -c 'echo trial-shell | cat && run /boot/HELLO.ELF'", &args) &&
        process_exec_timed(&args, 15) == 0;
    if (shell_ok) {
        bool committed = storage_trial_resolve(true);
        console_write(
            committed ? "Trial health: PASS, signed slot committed.\n"
                      : "Trial health: checks passed, commit requires recovery.\n");
        return committed;
    }
    console_write(storage_ok ? "Trial health: shell failed.\n" : "Trial health: storage failed.\n");
    if (storage_trial_resolve(false)) {
        console_write("Trial health: known-good slot retained.\n");
        (void)system_power_command("reboot", board, dtb);
    } else {
        console_write("Trial health: rejection write failed. Use osstatus before rebooting.\n");
    }
    return false;
}

static void command(const char *line);
static const char network_profile[] = "/data/net-profile", network_previous[] = "/data/net-profile.previous";

static bool profile_valid(const char *value, size_t n)
{
    if (n == 8 && equal(value, "ethernet")) { return true; }
    if (n == 4 && equal(value, "qemu")) { return true; }
    if (n < 6 || n > 37 || value[4] != ' ' ||
        !((value[0] == 'w' && value[1] == 'i' && value[2] == 'f' && value[3] == 'i') ||
          (value[0] == 'd' && value[1] == 'u' && value[2] == 'a' && value[3] == 'l')) ||
        value[5] == '-' || value[5] == ' ') {
        return false;
    }
    for (size_t i = 5; i < n; ++i) {
        if ((unsigned char)value[i] < 32 || (unsigned char)value[i] > 126) { return false; }
    }
    return true;
}
static bool profile_read(const char *path, char value[40], size_t *n)
{
    *n = 0;
    value[0] = 0;
    if (vfs_read(path, 0, value, 39, n) != FS_OK || *n > 37) { return false; }
    value[*n] = 0;
    return profile_valid(value, *n);
}

static enum fs_result network_profile_save(const char *value, size_t bytes)
{
    char current[40];
    size_t n;
    bool valid = profile_read(network_profile, current, &n);
    if (valid && n == bytes && equal(value, current)) { return FS_OK; }
    if (!valid) { valid = profile_read(network_previous, current, &n); }
    enum fs_result result = valid ? vfs_write(network_previous, current, n) : FS_OK;
    if (result == FS_OK) { result = vfs_write(network_profile, value, bytes); }
    return result == FS_OK ? vfs_data_sync() : result;
}

static bool network_profile_command(const char *line)
{
    const char *prefix = "netprofile";
    while (*prefix && *prefix == *line) {
        ++prefix;
        ++line;
    }
    if (*prefix || (*line && *line != ' ')) { return false; }
    char current[40];
    size_t n;
    bool valid = profile_read(network_profile, current, &n);
    if (!valid && profile_read(network_previous, current, &n)) {
        valid = true;
        console_write("Using previous network profile.\n");
    }
    if (!*line || equal(line, " show")) {
        console_write("Network profile: ");
        console_write(valid ? current : "none");
        console_write("\n");
        return true;
    }
    if (equal(line, " apply")) {
        if (!valid) {
            console_write("No usable network profile.\n");
            return true;
        }
        if (equal(current, "ethernet")) {
            command("ethup");
            command("ethdhcp up");
        } else if (equal(current, "qemu")) {
            command("qnet up");
        } else {
            char connect[40] = "netup ";
            for (size_t i = 5; i <= n; ++i) { connect[i + 1] = current[i]; }
            command(connect);
            if (current[0] == 'd') {
                command("ethup");
                command("ethdhcp up");
            }
        }
        return true;
    }
    const char *save = " save ";
    while (*save && *save == *line) {
        ++save;
        ++line;
    }
    size_t bytes = 0;
    while (line[bytes] && bytes < 40) { ++bytes; }
    if (*save || !profile_valid(line, bytes)) {
        console_write("Usage: netprofile save ethernet|qemu|wifi SSID|dual SSID; netprofile apply|show\n");
        return true;
    }
    enum fs_result result = network_profile_save(line, bytes);
    console_write(
        result == FS_OK ? "Network profile saved (credentials requested on connect).\n" : ramfs_error(result));
    if (result != FS_OK) { console_write("\n"); }
    return true;
}

static const char setup_path[] = "/data/first-boot";
enum { SETUP_ACCOUNT = 1, SETUP_NETWORK, SETUP_APPLY, SETUP_DONE };
struct setup_record {
    unsigned char version, step;
    char name[UOS_ACCOUNT_NAME], network[40];
};

static enum fs_result setup_load(struct setup_record *state)
{
    size_t n = 0;
    enum fs_result r = vfs_read(setup_path, 0, state, sizeof(*state), &n);
    if (r != FS_OK) { return r; }
    uint32_t size = 0;
    if (vfs_file_size(setup_path, &size) != FS_OK || n != sizeof(*state) || size != n || state->version != 1 ||
        state->step < SETUP_ACCOUNT || state->step > SETUP_DONE || !accounts_name_valid(state->name)) {
        return FS_CORRUPT;
    }
    size_t bytes = 0;
    while (bytes < sizeof(state->network) && state->network[bytes]) { ++bytes; }
    if (bytes == sizeof(state->network) || (bytes && !profile_valid(state->network, bytes))) { return FS_CORRUPT; }
    return FS_OK;
}

static bool setup_available(void)
{
    if (setup_disabled || !vfs_data_ownership()) { return false; }
    struct setup_record state;
    enum fs_result r = setup_load(&state);
    return r == FS_NOT_FOUND ? accounts_empty() : r == FS_OK && state.step != SETUP_DONE;
}

static bool setup_commit(struct setup_record *state, unsigned char step)
{
    state->step = step;
    if (vfs_write(setup_path, state, sizeof(*state)) == FS_OK && vfs_data_sync() == FS_OK) { return true; }
    console_write("Setup progress could not be saved.\n");
    return false;
}

static bool setup_input(struct terminal_line *line, const char *prompt, unsigned capacity)
{
    console_write(prompt);
    console_write("\n> ");
    (void)terminal_begin(line, capacity);
    for (;;) {
        irq_run_deferred();
        network_worker_service();
        int key = console_getc();
        if (key == CONSOLE_NO_INPUT) { continue; }
        unsigned previous = line->length, cursor = line->cursor;
        switch (terminal_feed(line, key)) {
            case TERM_ECHO: console_putc((char)key); break;
            case TERM_ERASE: console_write("\b \b"); break;
            case TERM_CLEAR:
            case TERM_REDRAW: terminal_redraw(line, previous, cursor); break;
            case TERM_LINE: console_write("\n"); return true;
            case TERM_CANCEL:
            case TERM_EOF:
            case TERM_REJECT:
            case TERM_RX_REJECT: console_write("\nSetup paused. Use setup to resume.\n"); return false;
            default: break;
        }
    }
}

static bool setup_owner(const char *name)
{
    struct uos_credentials found;
    return accounts_lookup(name, &found) && found.uid == 1000 && found.gid == 1000;
}

static void first_boot_setup(void)
{
    if (!setup_available()) {
        console_write("Setup is complete or unavailable on this data volume.\n");
        return;
    }
    if (vfs_data_enable_writes(false) != FS_OK) {
        console_write("Setup requires writable OurFS v7.\n");
        return;
    }
    struct setup_record state = {0};
    struct terminal_line input;
    if (setup_load(&state) == FS_NOT_FOUND) {
        if (!setup_input(&input, "First boot. Enter an account name: ", UOS_ACCOUNT_NAME)) { return; }
        if (!accounts_name_valid(input.bytes)) {
            console_write("Invalid account name. Use setup to try again.\n");
            return;
        }
        state.version = 1;
        for (unsigned i = 0; i <= input.length; ++i) { state.name[i] = input.bytes[i]; }
        if (!setup_commit(&state, SETUP_ACCOUNT)) { return; }
    }
    if (state.step == SETUP_ACCOUNT) {
        if (!setup_owner(state.name)) {
            char add[64] = "accountadd ";
            unsigned at = 11, i = 0;
            while (state.name[i]) { add[at++] = state.name[i++]; }
            const char *args = " 1000 1000 15";
            while (*args) { add[at++] = *args++; }
            add[at] = 0;
            (void)accounts_command(add);
            if (!setup_owner(state.name)) {
                console_write("Use setup to resume account creation.\n");
                return;
            }
        }
        if (!setup_commit(&state, SETUP_NETWORK)) { return; }
    }
    if (state.step == SETUP_NETWORK) {
        if (!setup_input(&input, "Setup network. Enter ethernet, wifi SSID, qemu, or offline: ", 40)) { return; }
        if (!equal(input.bytes, "offline")) {
            if (!profile_valid(input.bytes, input.length)) {
                console_write("Invalid network choice. Use setup to resume.\n");
                return;
            }
            for (unsigned i = 0; i <= input.length; ++i) { state.network[i] = input.bytes[i]; }
        }
        if (!setup_commit(&state, SETUP_APPLY)) { return; }
    }
    if (!setup_owner(state.name)) {
        console_write("Setup account is missing.\n");
        return;
    }
    size_t bytes = 0;
    while (state.network[bytes]) { ++bytes; }
    if (bytes && network_profile_save(state.network, bytes) != FS_OK) {
        console_write("Network choice could not be saved. Use setup to retry.\n");
        return;
    }
    if (!setup_commit(&state, SETUP_DONE)) { return; }
    console_write("Setup complete. Connect again with netprofile apply.\n");
    if (bytes && setup_input(&input, "Connect now? Enter y or press Enter to skip: ", 8) && equal(input.bytes, "y")) {
        command("netprofile apply");
    }
    if (!setup_input(&input, "Enter d for desktop login or Enter for the monitor: ", 8) || !equal(input.bytes, "d")) {
        return;
    }
    char login[64] = "desktop login ";
    for (unsigned i = 0; i < UOS_ACCOUNT_NAME; ++i) { login[14 + i] = state.name[i]; }
    command(login);
}

static void tcp_slot_release(void *slot) { (void)kfree(slot); }

static void command(const char *line)
{
    if (equal(line, "setup")) {
        first_boot_setup();
        return;
    }
    if (network_profile_command(line)) { return; }
    if (equal(line, "netdiag")) {
        for (unsigned i = 0; i < NET_LINK_COUNT; ++i) {
            struct tcp_link_info info;
            if (!tcp_link_info((enum net_link_id)i, &info)) { continue; }
            console_write(i ? "Wi-Fi/backup " : "Primary/wired ");
            console_write(info.online ? "online" : "offline - check link/DHCP");
            const uint8_t *addresses[] = {info.address, info.gateway, info.resolver};
            const char *labels[] = {" address=", " gateway=", " resolver="};
            for (unsigned j = 0; j < 3; ++j) {
                console_write(labels[j]);
                for (unsigned k = 0; k < 4; ++k) {
                    if (k) { console_putc('.'); }
                    console_u64(addresses[j][k]);
                }
            }
            console_write(" generation=");
            console_u64(info.generation);
            console_write(" last_error=");
            if (info.last_error < 0) { console_putc('-'); }
            console_u64(info.last_error < 0 ? (uint64_t)-info.last_error : (uint64_t)info.last_error);
            console_write("\n");
        }
        return;
    }
    if (equal(line, "tcpscale") || equal(line, "tcpscale on") || equal(line, "tcpscale off")) {
        if (line[8] && !tcp_configure_slots(line[10] == 'n' ? 1024 : 4, kvmalloc, tcp_slot_release)) {
            console_write("TCP capacity change refused while link is online.\n");
            return;
        }
        console_write("TCP slots allocated=");
        console_u64(tcp_slot_allocated());
        console_write(" limit=");
        console_u64(tcp_slot_capacity());
        console_write("\n");
        return;
    }
    if (equal(line, "tcpwindow") || equal(line, "tcpwindow large") || equal(line, "tcpwindow small")) {
        if (line[9]) { tcp_set_large_default(line[10] == 'l'); }
        console_write(
            tcp_large_default() ? "TCP new sockets: 128 KiB queues; scale=2.\n"
                                : "TCP new sockets: 4 KiB queues; scale=1.\n");
        return;
    }
    if (equal(line, "tcpcc") || equal(line, "tcpcc newreno") || equal(line, "tcpcc cubic")) {
        if (line[5]) { tcp_set_cubic_default(line[6] == 'c'); }
        console_write(
            tcp_cubic_default() ? "TCP congestion control for new sockets=CUBIC\n"
                                : "TCP congestion control for new sockets=NewReno\n");
        return;
    }
    if (crash_command(line) || flight_command(line) || secmon_command(line) || kcov_command(line)) { return; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (equal(line, "blkdiag read")) {
        console_write(
            virtio_block_diagnostic() ? "VirtIO block diagnostic read passed.\n"
                                      : "VirtIO block diagnostic read failed.\n");
        platform_storage_info();
        return;
    }
#endif
    if (equal(line, "resinfo")) {
        resource_report();
        return;
    }
    if (equal(line, "pcielink")) {
        pi5_pcie_link_command((const void *)firmware_dtb);
        return;
    }
    if (equal(line, "pcienvme")) {
        pi5_pcie_nvme_command((const void *)firmware_dtb);
        return;
    }
    if (pi5_pcie_nvme_action(line, (const void *)firmware_dtb)) { return; }
    if (equal(line, "pcieinfo") || equal(line, "pcieinfo rp1")) {
        pi5_pcie_command((const void *)firmware_dtb, line[8] ? PI5_PCIE_RP1 : PI5_PCIE_EXTERNAL, false);
        return;
    }
    if (equal(line, "pciewin") || equal(line, "pciewin rp1")) {
        pi5_pcie_command((const void *)firmware_dtb, line[7] ? PI5_PCIE_RP1 : PI5_PCIE_EXTERNAL, true);
        return;
    }
    if (equal(line, "ethprobe") || equal(line, "ethprobe reset")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, line[8] == ' ' ? ETH_PULSE : ETH_PROBE);
        return;
    }
    if (equal(line, "ethup") || equal(line, "ethdown")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, line[3] == 'u' ? ETH_UP : ETH_DOWN);
        return;
    }
    if (equal(line, "ethrecover")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, ETH_RECOVER);
        return;
    }
    if (equal(line, "ethstatus")) {
        rp1_ethernet_status();
        return;
    }
    if (equal(line, "ethstats")) {
        rp1_ethernet_stats();
        return;
    }
    if (equal(line, "ethipv6 prefer slaac") || equal(line, "ethipv6 prefer dhcp")) {
        rp1_ethernet_ipv6_preference(line[15] == 's');
        return;
    }
    if (equal(line, "ethdhcp") || equal(line, "ethdhcp up")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, line[7] ? ETH_DHCP_UP : ETH_DHCP);
        return;
    }
    if (equal(line, "ethdhcp cancel")) {
        rp1_ethernet_dhcp_cancel();
        return;
    }
    if (equal(line, "ethdhcp wait")) {
        rp1_ethernet_dhcp_wait();
        return;
    }
    if (equal(line, "ethdhcp renew")) {
        rp1_ethernet_dhcp_renew();
        return;
    }
    if (equal(line, "ethlease")) {
        rp1_ethernet_lease();
        return;
    }
    if (rp1_ipv4_route_command(line)) { return; }
    if (equal(line, "ethping")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, ETH_PING);
        return;
    }
    if (rp1_ethernet_address_command(line)) { return; }
    if (equal(line, "ethudpup")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, ETH_UDP_UP);
        return;
    }
    if (equal(line, "ethtcpup")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, ETH_TCP_UP);
        return;
    }
    if (equal(line, "ethloop") || equal(line, "etharp")) {
        rp1_ethernet_command(firmware_dtb, board.uart_base, line[3] == 'l' ? ETH_LOOP : ETH_ARP);
        return;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (debug_rsp_command(line)) { return; }
    if (equal(line, "acpiinfo")) {
        const unsigned char *p;
        uint32_t bytes;
        if (dt_property((const void *)firmware_dtb, 0x200000, "/chosen", "ouros,acpi-handoff", &p, &bytes) &&
            bytes == 4) {
            console_write("ACPI firmware handoff: MADT CPUs=");
            console_u64(p[3]);
            console_write(" FADT PSCI, MCFG ECAM, GICv2.\n");
            const unsigned char *tree = (const void *)firmware_dtb;
            unsigned stride = 0;
            if (dt_property(tree, 0x200000, "/chosen", "ouros,uefi-descriptor-bytes", &p, &bytes) && bytes == 4) {
                stride = (unsigned)p[2] << 8 | p[3];
            }
            if (stride >= 40 && dt_property(tree, 0x200000, "/chosen", "ouros,uefi-memory-map", &p, &bytes) && bytes &&
                !(bytes % stride)) {
                console_write("UEFI_HANDOFF_V1 map_bytes=");
                console_u64(bytes);
                console_write(" descriptor_bytes=");
                console_u64(stride);
                console_write(" device_path=");
                if (dt_property(tree, 0x200000, "/chosen", "ouros,uefi-device-path", &p, &bytes) && bytes > 4 &&
                    bytes <= 512) {
                    static const char hex[] = "0123456789abcdef";
                    for (unsigned i = 0; i < bytes; ++i) {
                        const char digits[] = {hex[p[i] >> 4], hex[p[i] & 15], 0};
                        console_write(digits);
                    }
                } else {
                    console_write("unavailable");
                }
                console_write("\n");
            }
            unsigned secure = 0;
            if (dt_property(tree, 0x200000, "/chosen", "ouros,uefi-secure-boot", &p, &bytes) && bytes == 4) {
                secure = p[3];
            }
            console_write("UEFI_SECURE_BOOT_V1 state=");
            console_write(secure == 2 ? "enabled\n" : secure == 1 ? "disabled\n" : "unknown\n");
        } else {
            console_write("Firmware handoff: device tree.\n");
        }
        return;
    }
    if (qemu_network_command(line) || balloon_command(line) || smmu_command(line, firmware_dtb) ||
        qemu_pci_command(line, firmware_dtb) || virtio_pci_rng_command(line, firmware_dtb)) {
        return;
    }
    if (qemu_md_command(line, firmware_dtb)) { return; }
    if (qemu_nvme_command(line, firmware_dtb)) { return; }
    if (qemu_sdhci_command(line, firmware_dtb)) { return; }
    if (qemu_audio_command(line, firmware_dtb)) { return; }
    if (virtio_gpu_command(line)) { return; }
    if (ourhv_command(line)) { return; }
    if (virtio_9p_command(line, firmware_dtb)) { return; }
#endif
    if (media_command(line, firmware_dtb)) { return; }
    if (fb_desktop_command(line)) { return; }
#ifdef OUROS_DEBUG_MEMORY
    if (hardening_command(line)) { return; }
#endif
    if (iso_command(line, firmware_dtb)) { return; }
    if (foreign_command(line, firmware_dtb)) { return; }
    if (cpu_idle_command(line) || attest_command(line) || keyring_command(line) || audit_command(line)) { return; }
    if (lockup_command(line)) { return; }
    if (maintenance_command(line)) { return; }
    if (page_swap_command(line, firmware_dtb)) { return; }
    if (rp1_command(line, firmware_dtb, board.uart_base)) { return; }
    if (rp1_gpio_command(line, firmware_dtb, board.uart_base)) { return; }
    if (gpio_command(line, firmware_dtb, board.uart_base)) { return; }
    if (rp1_bus_command(line, firmware_dtb, board.uart_base)) { return; }
    if (watchdog_command(line)) { return; }
    if (bt_hci_command(line)) { return; }
    if (rp1_dma_test_command(line, firmware_dtb, board.uart_base)) { return; }
    if (equal(line, "startup")) {
        startup(false, false);
        return;
    }
    if (equal(line, "devices")) {
        (void)storage_command(line);
        (void)pi5_pcie_nvme_action("removable info", (const void *)firmware_dtb);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        (void)qemu_nvme_command("removable info", firmware_dtb);
#endif
        return;
    }
    if (boot_profile_command(line)) { return; }
    if (equal(line, "bootstats")) {
        boot_stats();
        return;
    }
    if (process_command(line) || task_command(line) || file_command(line) || trust_time_command(line) ||
        trust_bundle_command(line) || sntp_command(line) || ntp_command(line) || fault_inject_command(line) ||
        accounts_command(line)) {
        return;
    }
    if (exception_command(line) || irq_command(line)) { return; }
    if (mmu_command(line)) { return; }
    if (arm_platform_command(line, (const void *)firmware_dtb)) { return; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (equal(line, "platformdevices")) {
        if (mmu_enabled()) {
            virtio_mmio_inventory(console_write);
        } else {
            console_write("Platform inventory requires mmuinit.\n");
        }
        return;
    }
#endif
    if (equal(line, "platformcheck")) {
        (void)platform_bringup(console_write, &board_ops);
        return;
    }
    if (device_inventory_command(line, (const void *)firmware_dtb, &board)) { return; }
    if (platform_health_command(
            line, (const void *)firmware_dtb, equal(board.name, "rpi5-header") || equal(board.name, "rpi5"))) {
        return;
    }
    if (system_power_command(line, board.name, firmware_dtb)) { return; }
    if (framebuffer_command(line)) { return; }
    if (page_monitor_command(line) || heap_command(line)) { return; }
    if (ktest_command(line) || arch_kernel_stack_command(line)) { return; }
    if (equal(line, "computeinfo")) {
        process_compute_info();
        return;
    }
    if (filesystem_command(line)) { return; }
    if (storage_command(line)) { return; }
    if (installer_command(line, firmware_dtb)) { return; }
    if (usb_command(line)) { return; }
    if (math_command(line)) { return; }
    if (equal(line, "cryptotest")) {
        console_write(
            crypto_selftest() ? "PASS: HMAC-SHA256 and HKDF-SHA256 published known-answer tests.\n"
                              : "FAIL: crypto known-answer tests; do not use authentication primitives.\n");
        return;
    }
    if (equal(line, "rngtest")) {
        platform_rng_test(firmware_dtb);
        return;
    }
    if (equal(line, "rnghealth")) {
        struct platform_entropy_health health = platform_rng_health();
        console_write("Entropy requests=");
        console_u64(health.requests);
        console_write(" bytes=");
        console_u64(health.bytes);
        console_write(" failures=");
        console_u64(health.failures);
        console_write(" last=");
        console_write(block_error(health.last));
        console_write("\n");
        return;
    }
    if (equal(line, "help")) {
        console_write(
            "help info uartinfo cpuinfo speculation meminfo uptime echo <text> clear reboot poweroff halt fault\n");
        console_write("suspend 1..60 (cooperative timer/input wake)\n");
        console_write("crash on | crash off | crashsave | crashinfo (persisted fault summary)\n");
        console_write("uartirq on | off | status | cpu 0xAFFINITY (direct PL011 receive route)\n");
        console_write("uarttx [throttle BYTES_PER_TICK] (console transmit ring; 0 = no throttle)\n");
        console_write("cpulist cpustate cpuidle cacheinfo atomictest\n");
        console_write(
            "ktest [memory|scheduler|vfs] (in-kernel unit tests) | kstackinfo | kstacktest [overflow] | computeinfo\n");
        console_write("attestinfo | auditinfo | keyload NAME [PATH]\n");
        console_write("smpstart|smppark|smpfault [0xAFFINITY]  smpinfo smptest smpstop\n");
        console_write("smpsubmit [rounds]  smpwait smpcancel\n");
        console_write("smpirq on|off  smpipi [0xAFFINITY]  smptlb [map]  smptimer\n");
        console_write("smpqueue [jobs]  smplock\n");
        console_write("smpmem [rounds]  smpmeminfo\n");
        console_write("platforminfo therminfo powerinfo rtcinfo rtcset <UTC> rtcsync\n");
        console_write("faninfo | fanauto on|off (Pi 5) | desktop [on|off|stats|wallpaper PATH|off]\n");
        console_write("rtcalarm [off | wait [SECONDS] | +SECONDS | set <UTC>]\n");
        console_write("poweroff wake <SECONDS> (Pi 5 RTC wake)\n");
        console_write("platformcheck | platformdevices (QEMU) | devlist [DT path|alias] | devinfo <DT path|alias>\n");
        console_write("mediainfo (device-tree media controllers) | mediacheck (camera/audio pipeline check)\n");
        console_write("resinfo (active hardware resource claims)\n");
        console_write("pcieinfo [rp1] | pciewin [rp1] | pcielink | pcienvme [attach|detach] (Pi 5 PCIe)\n");
        console_write("sdcut [recover] | nvmecut [recover] (marked spare v7 media)\n");
        console_write("gpiostatus | gpioirq [PIN] | rp1businfo | rp1gpioirq | rp1spitest | rp1pwmtest\n");
        console_write("watchdog status|arm <ms>|feed|off|test | btinfo|btloop|btprobe|btscan\n");
        console_write(
            "rp1info ethprobe [reset] ethup ethdown ethrecover ethstatus ethstats ethloop etharp ethping ethaddr [ip|IPv4/prefix] ethudpup ethtcpup\n");
        console_write("ethipv6 prefer slaac|dhcp\n");
        console_write("netroute IPv4 (selected TCP interface, source and next hop)\n");
        console_write("netprofile save ethernet|qemu|wifi SSID|dual SSID; netprofile show|apply; netdiag\n");
        console_write("netguard save | load (OurFS v7 firewall policy)\n");
        console_write("tcpcc [newreno|cubic] | tcpwindow [small|large] | tcpscale [on|off] | pantest\n");
        console_write("ethdhcp [up|wait|renew|cancel] | ethlease (wired DHCP)\n");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        console_write("debugbreak (GDB on QEMU UART1 with ouros.debug=on)\n");
        console_write("balloon on|info | rngpcitest | pciscan | smmu on|info | acpiinfo\n");
        console_write("qnet up|static IPv4|down|ping IPv4|dns NAME [SERVER [PORT]]|mdns|radvd PREFIX|dhcp6\n");
        console_write(
            "audio on|off|cap on|cap off|info | audiotest [duplex] | gpuinfo | gputest | nvmetest [write] | sdhciinfo | sdhcitest\n");
        console_write(
            "audio devices|select hda|select null; gpu outputs | gpu display WIDTH HEIGHT [output|span]|off|status\n");
        console_write("md mirror|stripe|status|rebuild N|stop (QEMU NVMe)\n");
        console_write("hvtest | hvinfo | 9pmount TAG (QEMU)\n");
#endif
        console_write("isomount IMAGE|md0|nvme0 | isomountat TARGET IMAGE|md0|nvme0 | isounmount\n");
        console_write("mediamount IMAGE|nvme0 [PARTUUID] | mediaeject\n");
        console_write("rp1msiinfo [bus|window|vector] (Pi 5 MSI-X inventory and probes)\n");
        console_write("rp1dmatest [cached] (Pi 5 DMA scratch copy)\n");
        console_write("rp1irqtest (GIC edge dispatch on test INTID)\n");
        console_write("gpioinfo <0..27> | gpiotest <0..27> | gpiopull <0..27> | gpioloop\n");
        console_write("utc | utc set <YYYY-MM-DDTHH:MM:SSZ> | utc clear\n");
        console_write(
            "ntpdate IPv4 [PORT] | ntp [start IPv4 [PORT [POLL]] | stop] | accountadd NAME UID GID CAPABILITY_MASK\n");
        console_write("accountpasswd|accountdisable|accountenable|accountrevoke NAME\n");
        console_write("accounthome NAME (provision or verify a private OurFS v7 home)\n");
        console_write("trustlist trustadd <SHA-256> trustcheck <SHA-256> <from UTC> <to UTC> trustclear\n");
        console_write("trustbundle <absolute path> <SHA-256>\n");
        console_write("startup (mount boot and data, enable MMU and timer, launch the serial shell)\n");
        console_write("bootselect [shell|desktop|rescue] | setup | devices\n");
        console_write("removable mount [rw|usb [rw]|ns ID] | removable eject | removable lost\n");
        console_write("display info | display preview 15|30|60 | display keep|revert\n");
        console_write("hdmimodes | hdmiaudio info|pcmtest | pcienvme test|recover\n");
        console_write("desktop [on|off|stats] | desktop login NAME | desktop lock-account NAME\n");
        console_write("bootstats (kernel startup timestamps and stage results)\n");
        console_write(
            "memmap memzones membench pageaudit pagealloc pagefree <slot> pagetest pcpinfo pcptest pageslots pagetrim <slot> <keep-pages>\npagezone <all|low32|high> | pagerun <pages> <alignment-pages> <boundary-pages|0> <all|low32|high>\n");
        console_write("mmuinfo mmuinit mmutest asidinfo asidbench cacheinfo cachebench\n");
        console_write("fbinfo fbtest fbansi fbon fboff (firmware HDMI framebuffer and UART mirror)\n");
        console_write("excinfo exctest irqinit irqinfo irqtest timerstart timerinfo timertest timerstop\n");
        console_write("smpirqtest e|l 0xAFFINITY (secondary edge or level SPI probe)\n");
        console_write("taskinfo schedtest (three cooperative kernel tasks; requires MMU and timer IRQs)\n");
        console_write("trace start|stop|dump  flightview  probe syscall|rx [default|load /PATH|off]\n");
        console_write(
            "appinfo elfshare forkinfo apptest apprun [-n COUNT] <ELF> [more paths] (EL0; requires MMU/timer)\n");
        console_write("proclimits [FOREGROUND SERVICES] (show or set EL0 slot limits)\n");
        console_write("procbudget [FOREGROUND_PAGES SERVICE_PAGES] (show or set EL0 page budgets)\n");
        console_write("oominfo compacttest compactrun <0x physical address> <1..64 pages>\n");
        console_write("vmpressure [LOW_PAGES HIGH_PAGES] | iopark [0..100]\n");
        console_write("swapinfo | swapon /data/<new-file> | swapoff\n");
        console_write("appmulti [-t 1..30] [-n COUNT] <ELF> [more paths] (requires smpstart and smpirq on)\n");
        console_write("preempttest (EL1 timer preemption and priority-inheritance mutexes)\n");
        console_write("proclog (recent process lifecycle events)\n");
        console_write("timerobjects (process timer usage)  waitinfo (queued waits)  deadlineinfo (timer IRQs)\n");
        console_write("svc | svc list | svc status|stop|restart [NAME]\n");
        console_write("svc boot /PATH | svc matrix | svc sched INTERVAL BUDGET -n NAME ELF [arguments]\n");
        console_write(
            "svc start [-n NAME [-d DEPENDENCY]] [-m MASK] [-u ACCOUNT] [-p TCP_PORT] [-r RETRIES] [-b primary|secondary ADDRESS] [-L PAGES FDS CPU_MS PERIOD_MS] ELF [arguments]\n");
        console_write(
            "pkgtrust pkgplan pkgimport pkginstall pkglist pkginfo pkgverify pkgstart pkgpath pkgprune pkgrollback pkgremove\n");
        console_write("pkgrefresh [catalog [index]] | pkgrotate PATH|stage PATH|status|commit\n");
        console_write("appexec <ELF> [arguments] tooltest (EL0 utilities and sleeping processes)\n");
        console_write(
            "appshell | appsmpshell | appterm <1..3600 seconds> <ELF> [arguments] (interactive EL0 serial session)\n");
        console_write("appvts (four independent shell consoles)\n");
        console_write("appinstall <source ELF> </data/new-file> (validated ELF, no overwrite)\n");
        console_write("appupdate <source ELF> </data/existing-file> (validated atomic update)\n");
        console_write("appadd | appupgrade <name> <version> <ELF>; applist; appstart <name> [arguments]\n");
        console_write("approllback | appuninstall <name> (managed applications)\n");
        console_write("taskiotest (cooperative file I/O and automatic owner cleanup) fileinfo filetest\n");
        console_write("fopen <path> r|rw|w | fread <handle> <1..512> | fwrite <handle> <text>\n");
        console_write("fseek <handle> <signed offset> set|cur|end | fclose <handle>\n");
        console_write("datainit datainfo sync (persistent /data on the preformatted data partition)\n");
        console_write("exchange mount (read access) | exchange on (enable FAT32 writes)\n");
        console_write("datacheck (verify on-disk data generations) | datarepair (repair OurFS v7)\n");
        console_write("datascrub [reset] (check the next slice of OurFS v7 file blocks)\n");
        console_write(
            "maint scrub INTERVAL BUDGET | maint rotate INTERVAL | maint status|off | support export [exchange]\n");
        console_write("bootslot (firmware boot observation) | overlaymount [NAME]\n");
        console_write("osstatus osinstall osupgrade oscommit osrollback osrecover\n");
        console_write("datawrite on | datawrite deferred (enable writes on mounted v6 storage)\n");
        console_write(
            "overlaymount | reflink <source> <target> | snapshot <source> <target> | unsnapshot <snapshot>\n");
        console_write(
            "datatrim [block] | datacompress PATH [on|off] | snapshotinfo [path] | snapshotdetach <path> | snapshotreclaim | dataquota <path> [inodes blocks]\n");
        console_write("datahistory /data/PATH | datarecover /data/OLD /data/NEW (v5)\n");
        console_write("heapinfo heaptest heapvmtest heapalloc <bytes> heapfree <slot>\n");
        console_write("cryptotest (published vectors) rngtest rnghealth keyinfo keyforget NAME\n");
        console_write("keytest (offline AES/CMAC/unwrap/PTK/M2/M4/key-data/M3-retry vectors; no radio)\n");
        console_write(
            "nettest (offline DHCP/ARP/ICMP/DNS fixtures) wifidhcp <SSID> (DHCP test) wifiping <SSID> (gateway test) netinfo\n");
        console_write(
            "wificonnect <SSID> (foreground network console; ping IPv4/hostname, nslookup, netinfo, disconnect)\n");
        console_write("netup [-r|-R] <SSID> netping [IPv4] netrenew netinfo netdown (background Wi-Fi)\n");
        console_write("radio scan | join [-r|-R] SSID | status | disconnect\n");
        console_write("networktest [el0] (cooperative worker check)\n");
        console_write("p256test (SAE group-19 arithmetic/public vectors; no authentication)\n");
        console_write("h2etest (H2E token/password-element public fixtures; no connection)\n");
        console_write("saetest (in-memory SAE commit/confirm public exchange; no radio)\n");
        console_write("Math tests cache PASS/FAIL until reboot; append ' force' to rerun.\n");
        console_write("pwd ls [path] cd [path] cat <path> mkdir <path> touch <path>\n");
        console_write("write <path> <text> rm <path> rmdir <path> fsinfo\n");
        console_write(
            "storageinit storageinfo storagetest storagebench sdinfo sdprobe sdtest sdscan [tail] sdbatch [tail] wifi wifiinfo wifiprobe wifiinit wificores\n");
        console_write("wififiles (verify /boot assets) wifiload (upload/readback; radio CPU stays halted)\n");
        console_write("wifistart (release verified firmware; check shared memory; no connection yet)\n");
        console_write("wificontrol (F2/SDPCM and read-only firmware version queries)\n");
        console_write("wificaps (features/MAC) wifiprepare <CC> (verify/load CLM, set/read country)\n");
        console_write("wifiscan (refresh the passive scan after preparation)\n");
        console_write("wifitarget <SSID> (cached WPA3 cipher/PMF preflight; no association)\n");
        console_write("wifiauthprep <SSID> (temporary firmware SAE/PMF/event test, then restore)\n");
        console_write("wifijoinprobe <SSID> (bounded external-SAE request probe; then DOWN/restore)\n");
        console_write("wifisaeprobe <SSID> (hidden password, one fresh commit/reply, then DOWN/restore)\n");
        console_write("wifisaeauth <SSID> (hidden password, live SAE confirms, then DOWN/restore; no IP)\n");
        console_write(
            "wifiassoc <SSID> (hidden password, verified SAE/M3, key-install/live-M4 test; then DOWN/delete)\n");
        console_write("usbinfo usbprobe (discovery diagnostics)\n");
        console_write("usbdevices (cached descriptors) usbports (live USB ports)\n");
        console_write("usbidentify | usbkeytest [usb0|usb1] <USB2 port> | usbkbd/usbmouse [auto|off|USB2 port]\n");
        console_write("usbcheck (after storageinit; read-only ring reuse and disk check)\n");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        console_write("usbcheck worker 0xAFFINITY (QEMU MSI-X storage validation)\n");
#endif
        console_write("mv <source-file> <new-path> (same filesystem; no overwrite) | stat <path>\n");
        console_write("replace <source-file> <target> (atomic publication; consumes source)\n");
        console_write("dataexport [previous] | datarestore /boot/DATA.BAK (empty /data; v5 accepts v4 archives)\n");
        console_write("usbtest (takes over one USB controller, tests DMA, halts it; reboot to repeat)\n");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        console_write("usbtest irq 0xAFFINITY (QEMU xHCI worker IRQ probe)\n");
        console_write("usbtest msi 0xAFFINITY (QEMU xHCI worker MSI probe)\n");
        console_write("usbtest msix 0xAFFINITY (QEMU xHCI worker MSI-X probe)\n");
        console_write("usbtest drain 0xAFFINITY (QEMU xHCI worker completion and ring wrap probe)\n");
#endif
        console_write("usbenum (direct USB2 device descriptors; reboot before usbtest/usbenum reuse)\n");
    } else if (equal(line, "info")) {
        console_write("OurOS development kernel | board=");
        console_write(board.name);
        console_write(" | EL");
        console_u64(cpu_el());
        console_write(" | entered EL");
        console_u64(entry_el);
        console_write("\nFirmware DTB pointer=");
        console_hex(firmware_dtb);
        console_write("\nKernel monitor; polling UART; MMU ");
        console_write(mmu_enabled() ? "on\n" : "off\n");
        console_write(
            ramfs_get_stats().ready ? "Root filesystem: RAMFS (volatile).\n" : "Root filesystem unavailable.\n");
    } else if (equal(line, "uarttx") || prefixed_number(line, "uarttx throttle ", &(unsigned){0})) {
        unsigned throttle;
        if (prefixed_number(line, "uarttx throttle ", &throttle)) { uart_tx_throttle(throttle); }
        struct uart_tx_status tx = uart_tx_status();
        console_write("Console TX ring: enabled=");
        console_write(tx.enabled ? "yes" : "no");
        console_write(" direct=");
        console_u64(tx.direct);
        console_write(" queued=");
        console_u64(tx.queued);
        console_write(" drained=");
        console_u64(tx.drained);
        console_write(" synchronous=");
        console_u64(tx.synchronous);
        console_write(" full_waits=");
        console_u64(tx.full_waits);
        console_write(" services=");
        console_u64(tx.services);
        console_write(" peak=");
        console_u64(tx.peak);
        console_write(" pending=");
        console_u64(tx.pending);
        console_write(" throttle=");
        console_u64(tx.throttle);
        console_write("\n");
    } else if (equal(line, "uartinfo")) {
        struct uart_rx_status status = uart_rx_status();
        console_write(status.fifo ? "PL011 FIFO=on" : "PL011 FIFO=off");
        console_write(" rx_bytes=");
        console_u64(status.bytes);
        console_write(" framing=");
        console_u64(status.framing);
        console_write(" parity=");
        console_u64(status.parity);
        console_write(" breaks=");
        console_u64(status.breaks);
        console_write(" overruns=");
        console_u64(status.overruns);
        console_write(status.interrupt_mode ? " mode=irq" : " mode=poll");
        console_write(" rx_irqs=");
        console_u64(status.interrupts);
        console_write(" queue_overflows=");
        console_u64(status.queue_overflows);
        console_write(" worker_irqs=");
        console_u64(status.worker_interrupts);
        console_write(" queued=");
        console_u64(status.queued);
        console_write(" discarded=");
        console_u64(status.discarded);
        console_write("\n");
    } else if (equal(line, "cpuinfo")) {
        uint64_t midr;
        __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
        console_write("MIDR=");
        console_hex(midr);
        console_write(" timer_hz=");
        console_u64(timer_frequency());
        console_write("\n");
    } else if (equal(line, "speculation")) {
        speculation_report();
    } else if (equal(line, "meminfo")) {
        memory_print_info();
    } else if (equal(line, "memzones")) {
        memory_print_zones();
    } else if (equal(line, "memmap")) {
        memory_print_map();
    } else if (equal(line, "pagetest")) {
        (void)memory_page_test();
    } else if (equal(line, "uptime")) {
        uint64_t hz = timer_frequency();
        console_write("uptime_seconds=");
        console_u64(hz ? cpu_uptime_ticks() / hz : 0);
        console_write("\n");
    } else if (equal(line, "echo")) {
        console_write("\n");
    } else if (line[0] == 'e' && line[1] == 'c' && line[2] == 'h' && line[3] == 'o' && line[4] == ' ') {
        console_write(line + 5);
        console_write("\n");
    } else if (equal(line, "clear")) {
        const char *escape = "\033[2J\033[H";
        while (*escape) { uart_putc(*escape++); }
        framebuffer_console_clear();
    } else if (equal(line, "halt")) {
        if (!network_worker_stop()) {
            console_write("Halt refused: Wi-Fi worker still running.\n");
            return;
        }
        if (!smp_shutdown()) {
            console_write("Halt refused: secondary CPU shutdown unverified.\n");
            return;
        }
        irq_fatal_stop();
        console_write("CPU halted. Reset the board or close the emulator.\n");
        cpu_halt();
    } else if (equal(line, "fault")) {
        if (!network_worker_stop()) {
            console_write("Fault test refused: Wi-Fi worker still running.\n");
            return;
        }
        __asm__ volatile("brk #0x42");
    } else if (line[0] == 'p' && line[1] == 'a' && line[2] == 'n' && line[3] == 'i' && line[4] == 'c' &&
               line[5] == 't' && line[6] == 'e' && line[7] == 's' && line[8] == 't' && line[9] == ' ') {
        if (!network_worker_stop()) {
            console_write("Panic test refused: Wi-Fi worker still running.\n");
            return;
        }
        (void)crash_panic_test(line + 10);
    } else if (*line) {
        console_write("Unknown command. Type help.\n");
    }
}
/* kernel_main never returns, so it signs no return address of its own: it
 * turns on pointer authentication for every function it calls (task 564). */
#ifdef OUROS_BRANCH_PROTECTION
__attribute__((target("branch-protection=bti")))
#endif
void kernel_main(uintptr_t dtb, unsigned long boot_el)
{
    kcov_enable(); /* -KernelCoverage only: start recording blocks */
    /* Before any EL0 code runs or a secondary CPU starts. */
    speculation_init();
    boot_entry_ticks = timer_ticks();
    attest_boot(
        dtb, boot_requested(dtb, "ouros.enforce_sig=", NULL) && !boot_requested(dtb, "ouros.enforce_sig=", "0"));
    cpu_idle_start(0);
    entry_el = boot_el;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    ourhv_init(boot_el);
#endif
    firmware_dtb = dtb;
    process_setup(dtb);
    platform_health_init((const void *)dtb);
    if (!board_init(&board, dtb)) { cpu_halt(); }
    bool header = equal(board.name, "rpi5-header");
    const struct resource_range uart[] = {
        {RESOURCE_MMIO, 0, board.uart_base, 0x100}, {RESOURCE_GPIO, RP1_GPIO_BASE, 14, 2}};
    const struct resource_range hat = {RESOURCE_GPIO, RP1_GPIO_BASE, 0, 2};
    if (!resource_acquire("serial-console", uart, header ? 2 : 1) || (header && !resource_acquire("hat-id", &hat, 1))) {
        cpu_halt();
    }
    console_ready = true;
    boot_ticks = timer_ticks();
    boot_mark("console", true);
    console_write("\nOurOS: AArch64 kernel booted\n");
#ifdef OUROS_BUILD_COMMIT
    console_write("Build commit=" OUROS_BUILD_COMMIT "\n");
#endif
    unsigned weak_guards = hardening_weak_guards();
    if (weak_guards) {
        console_write("Security: no firmware rng-seed; ");
        console_u64(weak_guards);
        console_write(" stack guards use a guessable timer seed.\n");
    }
    console_write(board.uart_clock ? "DTB discovered PL011 at " : "Firmware configured PL011 at ");
    console_hex(board.uart_base);
    if (board.uart_clock) {
        console_write(" clock_hz=");
        console_u64(board.uart_clock);
    } else {
        console_write(" (baud/clock preserved)");
    }
    console_write("\nBoard=");
    console_write(board.name);
    console_write(" entered EL");
    console_u64(entry_el);
    console_write(" running EL");
    console_u64(cpu_el());
    console_write("\n");
    /* Write-back EL0, kernel text and heap is the default. ouros.cache=nc
     * keeps every RAM mapping Normal-NC with both caches off. Duplicate or
     * malformed cache arguments also select the uncached profile. */
    bool cache_default = !boot_requested(dtb, "ouros.cache=", NULL);
    bool cache_user = cache_default || boot_requested(dtb, "ouros.cache=", "wb-user");
    bool cache_text = cache_user || boot_requested(dtb, "ouros.cache=", "wb-text");
    if (cache_default) { console_write("Cache: default write-back profile; boot with ouros.cache=nc to disable.\n"); }
    memory_boot_init(
        dtb, board.name, board.uart_base, cache_text || boot_requested(dtb, "ouros.cache=", "wb"), cache_user);
    mmu_setup(board.name, dtb, cache_text);
    irq_setup(board.name, dtb);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    debug_rsp_init(dtb, !exec_signature_required() && boot_requested(dtb, "ouros.debug=", "on"));
#endif
    bool pages_ready = pages_stats().ready;
    boot_mark("page-allocator", pages_ready);
    console_write(
        pages_ready ? "Physical page allocator ready; type meminfo or memmap.\n"
                    : "Physical page allocator disabled; type meminfo for the reason.\n");
    bool cached_heap = page_pool_range(PAGE_POOL_HEAP).size != 0;
#ifdef OUROS_DEBUG_MEMORY
    boot_mark("early-mmu", mmu_ensure_enabled());
#else
    if (cached_heap) { boot_mark("early-mmu", mmu_ensure_enabled()); }
#endif
#ifdef OUROS_BRANCH_PROTECTION
    /* A PAC depends on the translation regime, so no signed frame may span
     * the MMU enable: turn signing on only once the MMU is on (task 564). */
    uint64_t key[2];
    if (mmu_enabled() && branch_protection_key(key, true)) { arch_pac_enable(key[0], key[1]); }
#endif
    bool heap_ready = heap_init_with_pages(cached_heap ? cache_heap_pages : page_alloc_run);
    boot_mark("heap", heap_ready);
    console_write(
        heap_ready ? "Kernel heap ready; type heapinfo or heaptest.\n"
                   : "Kernel heap disabled: physical allocator unavailable.\n");
#ifdef OUROS_DEBUG_MEMORY
    if (heap_ready) { console_write("Kernel heap guards and KASAN-lite active.\n"); }
#endif
    enum fs_result fs = ramfs_init(board.name);
    boot_mark("ramfs", fs == FS_OK);
    if (fs == FS_OK) {
        console_write("Root filesystem ready: RAMFS at / (volatile).\n");
    } else {
        console_write("Root filesystem unavailable: ");
        console_write(ramfs_error(fs));
        console_write("\n");
    }
    if (framebuffer_qemu_ramfb() && mmu_ensure_enabled() && framebuffer_console_start()) {
        struct fb_mode mode;
        console_write("QEMU ramfb console ready");
        if (framebuffer_device_mode(&mode)) {
            console_write(" at ");
            console_u64(mode.width);
            console_write("x");
            console_u64(mode.height);
        }
        console_write(".\n");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (qemu_input_start()) { console_write("QEMU virtio input ready.\n"); }
#endif
    }
    namespace_init(board.name);
    bool rescue = boot_requested(dtb, "ouros.startup=", "rescue");
    if (rescue) { storage_set_rescue(); }
    storage_setup(board.name, dtb);
    gpio_setup(board.name, dtb);
    watchdog_setup(board.name, dtb);
    if (!rescue && boot_requested(dtb, "ouros.clock=", "rtc")) {
        uint64_t seconds;
        if (!platform_rtc_sample(board.name, (const void *)dtb, &seconds) || !system_utc_set(seconds, true)) {
            console_write("Boot RTC unavailable. UTC remains unset.\n");
        }
    }
    bt_hci_setup(board.name, dtb);
    crash_enable(boot_requested(dtb, "ouros.crash=", "on"));
    usb_setup(board.name, dtb, board.uart_base);
    boot_mark("device-setup", true);
    bool report = boot_requested(dtb, "ouros.bootstats=", "on");
    bool healthy = rescue || !boot_requested(dtb, "ouros.trialhealth=", "auto") || trial_health(board.name, dtb);
    setup_disabled = rescue || !healthy;
#ifdef OUROS_RO_AFTER_INIT
    /* Boot-only data becomes read-only before any process or secondary CPU
     * starts (task 564). */
    int sealed = mmu_seal_ro_after_init();
    console_write(sealed >= 0 ? "ro_after_init: " : "ro_after_init: not sealed; the MMU is off or ");
    if (sealed >= 0) {
        console_u64((unsigned)sealed);
        console_write(" pages read-only.\n");
    } else {
        console_write("the section is not mapped in pages.\n");
    }
#endif
    if (healthy && !rescue && !boot_requested(dtb, "ouros.startup=", "resc")) {
        if (boot_requested(dtb, "ouros.root=", "v7")) {
            enum fs_result result = storage_mount_boot() && storage_mount_data() ? vfs_root_v7_enable() : FS_NOT_READY;
            if (result == FS_OK) {
                console_write("Root mounted: OurFS v7 at /.\n");
            } else {
                console_write("root: OurFS v7 check failed (");
                console_write(ramfs_error(result));
                console_write("); using RAM root\n");
            }
        } else if (boot_requested(dtb, "ouros.root=", "data-overlay")) {
            bool mounted = storage_mount_boot() && storage_mount_data() && vfs_root_overlay_enable() == FS_OK;
            console_write(
                mounted ? "Root overlay active: OurFS v7 over RAMFS.\n"
                        : "Root overlay unavailable. Using volatile RAMFS.\n");
        }
    }
    if (healthy && !rescue && boot_requested(dtb, "ouros.startup=", "server")) {
        startup_server();
        boot_mark("monitor-ready", true);
        if (report) { boot_stats(); }
    } else if (healthy && !rescue && boot_requested(dtb, "ouros.startup=", "shell")) {
        startup(true, report);
    } else if (healthy && !rescue && boot_requested(dtb, "ouros.startup=", "init")) {
        startup_init();
        boot_mark("monitor-ready", true);
        if (report) { boot_stats(); }
    } else {
        if (rescue) {
            console_write(
                "OurOS rescue monitor: boot disk read-only; release reconciliation disabled.\n"
                "Use rescue menu for diagnostics, or storageinit, datainit, rescue export LBA, rescue repair or rescue pkginstall.\n");
        } else if (boot_requested(dtb, "ouros.startup=", "resc")) {
            console_write(
                "OurOS recovery monitor. Use storageinit, datainit, datacheck or help for package commands.\n");
        }
        if (rescue || !healthy || boot_requested(dtb, "ouros.startup=", "resc")) {
            if (mmu_ensure_enabled() && framebuffer_console_start()) { (void)xhci_keyboard_enable(true, 0); }
            (void)storage_command("rescue menu");
        }
        console_write("Storage is opt-in: storageinit attempts read-only FAT32 at /boot.\n");
#ifdef OUROS_PI5
        console_write("Pi storageinit: SD handoff, or experimental read-only USB2 pendrive.\n");
        console_write("For USB storage use storageinit before usbtest/usbenum on a fresh boot.\n");
        console_write("USB discovery: usbinfo (DT), usbprobe (read-only controller registers).\n");
#endif
        boot_mark("monitor-ready", true);
        if (report) { boot_stats(); }
    }
    platform_memory_report(console_write);
    console_write("Kernel monitor ready. Type help.\n> ");
    struct terminal_line line;
    (void)terminal_begin(&line, TERMINAL_BYTES);
    /* Watch the monitor loop for soft lockups, but not a command (task 585). */
    (void)lockup_soft_scope(true);
    for (;;) {
        lockup_progress();
        irq_run_deferred();
        crash_service();
        audit_service();
        maintenance_poll(timer_ticks());
        platform_health_service(true);
        balloon_service();
        network_worker_service();
        int input = console_getc();
        if (input == CONSOLE_NO_INPUT) {
            process_service_step();
            process_monitor_idle();
        }
        if (input == CONSOLE_NO_INPUT || input == 4) { continue; }
        unsigned previous = line.length, cursor = line.cursor;
        switch (terminal_feed(&line, input)) {
            case TERM_NONE:
            case TERM_EOF:
            case TERM_UP:
            case TERM_DOWN:
            case TERM_COMPLETE: continue;
            case TERM_ECHO: console_putc((char)input); continue;
            case TERM_ERASE: console_write("\b \b"); continue;
            case TERM_CLEAR:
            case TERM_REDRAW: terminal_redraw(&line, previous, cursor); continue;
            case TERM_CANCEL: console_write("^C\n"); break;
            case TERM_REJECT: console_write("\nInput too long; command discarded.\n"); break;
            case TERM_RX_REJECT: console_write("\nSerial receive error; input discarded.\n"); break;
            case TERM_LINE:
                console_write("\n");
                (void)lockup_soft_scope(false);
                command(line.bytes);
                (void)lockup_soft_scope(true);
                break;
        }
        (void)terminal_begin(&line, TERMINAL_BYTES);
        console_write("> ");
    }
}
