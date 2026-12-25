#include "process.h"
#include "ipv6.h"
#include "network_session.h"
#include "process_events.h"
#include "process_event_names.h"
#include "user_timers.h"
#include "package.h"
#include "vfs.h"
#include "console.h"
#include "heap.h"
#include "user_abi.h"
#include "accounts.h"
#include "user_vm.h"
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static void space(const char **p)
{
    while (**p == ' ') { ++*p; }
}
static int word(const char **p, char *out, size_t capacity)
{
    space(p);
    if (!**p) { return 0; }
    size_t n = 0;
    while (**p && **p != ' ') {
        if (n + 1 >= capacity) { return -1; }
        out[n++] = *(*p)++;
    }
    out[n] = 0;
    return 1;
}
static void failure(enum fs_result r)
{
    console_write("app: ");
    console_write(ramfs_error(r));
    console_write("\n");
}
static void process_events_report(void)
{
    struct uos_process_events page;
    uint64_t cursor = 0;
    do {
        process_events_read(cursor, 0, 0, &page);
        if (!cursor) {
            console_write("Process history overwritten=");
            console_u64(page.expired);
            console_write(" latest=");
            console_u64(page.latest);
            console_write("\n");
        }
        for (unsigned i = 0; i < page.count; ++i) {
            const struct uos_process_event *e = &page.rows[i];
            console_u64(e->sequence);
            console_write(" ");
            console_u64(e->uptime_ms);
            console_write(" ");
            console_write(process_event_name(e->event));
            console_write(" ");
            console_write(process_role_name(e->role));
            console_write(" pid=");
            console_u64(e->pid);
            console_write(" ppid=");
            console_u64(e->ppid);
            console_write(" reason=");
            console_write(process_stop_name(e->reason));
            console_write(" code=");
            console_u64(e->code);
            console_write(" signal=");
            console_u64(e->signal);
            if (e->event == UOS_PROCESS_EVENT_REAP) { console_write(e->flags ? " cleanup=failed" : " cleanup=ok"); }
            console_write("\n");
        }
        cursor = page.cursor;
    } while (cursor < page.latest);
}
static bool take_option(const char **p, char option)
{
    space(p);
    if ((*p)[0] != '-' || (*p)[1] != option || ((*p)[2] && (*p)[2] != ' ')) { return false; }
    *p += 2;
    return true;
}
struct service_spec {
    struct app_args args;
    struct process_service_limits limits;
    char name[SERVICE_NAME_MAX + 1], dependency[SERVICE_NAME_MAX + 1];
    bool named;
};
static bool service_parse(const char *p, struct service_spec *row)
{
    row->limits.permissions = UOS_POLICY_ALL;
    if (take_option(&p, 'n')) {
        if (word(&p, row->name, sizeof(row->name)) != 1) { return false; }
        row->named = true;
        if (take_option(&p, 'd')) {
            if (word(&p, row->dependency, sizeof(row->dependency)) != 1) { return false; }
        }
    }
    if (take_option(&p, 'm')) {
        char mask[3];
        if (word(&p, mask, sizeof(mask)) != 1 || !app_args_uint(mask, UOS_POLICY_ALL, &row->limits.permissions)) {
            return false;
        }
    }
    if (take_option(&p, 'u')) {
        char name[UOS_ACCOUNT_NAME];
        struct uos_credentials account;
        if (!row->named || word(&p, name, sizeof(name)) != 1 || !accounts_lookup(name, &account)) { return false; }
        row->limits.uid = account.uid;
        row->limits.gid = account.gid;
        row->limits.permissions &= account.capabilities;
    }
    if (take_option(&p, 'p')) {
        char port[6];
        if (word(&p, port, sizeof(port)) != 1 || !app_args_uint(port, 65535, &row->limits.bind_port) ||
            !row->limits.bind_port || !(row->limits.permissions & UOS_ALLOW_NETWORK)) {
            return false;
        }
    }
    if (take_option(&p, 'c')) { row->limits.critical = true; }
    if (take_option(&p, 'r')) {
        char retries[4];
        if (word(&p, retries, sizeof(retries)) != 1 ||
            !app_args_uint(retries, SERVICE_MAX_RETRIES, &row->limits.retries)) {
            return false;
        }
        row->limits.custom_retries = true;
    }
    if (take_option(&p, 'b')) {
        char interface[12], address[48];
        if (word(&p, interface, sizeof(interface)) != 1 || word(&p, address, sizeof(address)) != 1) { return false; }
        struct tcp_binding *binding = &row->limits.binding;
        if (same(interface, "primary")) {
            binding->interface = NET_LINK_PRIMARY;
        } else if (same(interface, "secondary")) {
            binding->interface = NET_LINK_WIFI;
        } else {
            return false;
        }
        if (network_parse_ipv4(address, binding->address)) {
            binding->family = 4;
        }
#if !defined(OUROS_RPI_ZERO2W)
        else if (ipv6_parse(address, binding->address) && binding->interface == NET_LINK_PRIMARY) {
            binding->family = 6;
        }
#endif
        else {
            return false;
        }
    }
    if (take_option(&p, 'L')) {
        unsigned *const fields[] = {
            &row->limits.pages, &row->limits.descriptors, &row->limits.cpu_quota_ms, &row->limits.cpu_period_ms};
        const unsigned maximum[] = {UINT32_MAX, UOS_NUMBERED_FD_MAX, 1000, 1000};
        for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
            char number[11];
            if (word(&p, number, sizeof(number)) != 1 || !app_args_uint(number, maximum[i], fields[i]) || !*fields[i]) {
                return false;
            }
        }
    }
    return app_args_parse(p, &row->args);
}
static bool service_start(const struct service_spec *row)
{
    return process_service_start_limited(
        &row->args, row->named ? row->name : NULL, row->dependency[0] ? row->dependency : NULL, &row->limits);
}
enum { SERVICE_BOOT_ROWS = 8, SERVICE_BOOT_BYTES = 4096 };
struct service_tree {
    char text[SERVICE_BOOT_BYTES + 1];
    struct service_spec rows[SERVICE_BOOT_ROWS];
    unsigned order[SERVICE_BOOT_ROWS], count;
};
static int service_row(const struct service_tree *tree, const char *name)
{
    for (unsigned i = 0; i < tree->count; ++i) {
        if (same(tree->rows[i].name, name)) { return (int)i; }
    }
    return -1;
}
static bool service_tree_parse(const char *path, struct service_tree *tree)
{
    uint32_t size;
    size_t read = 0;
    if (vfs_file_size(path, &size) != FS_OK || !size || size > SERVICE_BOOT_BYTES ||
        vfs_read(path, 0, tree->text, size, &read) != FS_OK || read != size) {
        return false;
    }
    for (unsigned i = 0; i < size; ++i) {
        if (!tree->text[i]) { return false; }
    }
    for (char *line = tree->text; *line;) {
        char *next = line;
        while (*next && *next != '\n') { ++next; }
        if (next > line && next[-1] == '\r') { next[-1] = 0; }
        if (*next) { *next++ = 0; }
        const char *p = line;
        space(&p);
        if (*p && *p != '#') {
            if (tree->count == SERVICE_BOOT_ROWS) { return false; }
            struct service_spec *row = &tree->rows[tree->count];
            if (!service_parse(p, row) || !row->named || service_row(tree, row->name) >= 0 ||
                process_service_configured(row->name)) {
                return false;
            }
            ++tree->count;
        }
        line = next;
    }
    return tree->count != 0;
}
static bool service_tree_order(struct service_tree *tree)
{
    bool ordered[SERVICE_BOOT_ROWS] = {0};
    for (unsigned pos = 0; pos < tree->count; ++pos) {
        bool found = false;
        for (unsigned i = 0; i < tree->count; ++i) {
            if (ordered[i]) { continue; }
            const char *dependency = tree->rows[i].dependency;
            int parent = *dependency ? service_row(tree, dependency) : -1;
            if (*dependency && (parent < 0 || !ordered[parent])) { continue; }
            tree->order[pos] = i;
            ordered[i] = true;
            found = true;
            break;
        }
        if (!found) { return false; }
    }
    return true;
}
static bool service_boot(const char *path)
{
    struct service_tree *tree = kmalloc(sizeof(*tree));
    if (!tree) { return false; }
    *tree = (struct service_tree){0};
    bool ok = service_tree_parse(path, tree) && service_tree_order(tree);
    if (ok) {
        unsigned launched = 0;
        while (launched < tree->count) {
            const struct service_spec *row = &tree->rows[tree->order[launched]];
            if (!service_start(row)) {
                (void)process_service_forget(row->name);
                ok = false;
                break;
            }
            console_write("Service booted ");
            console_write(row->name);
            console_write("\n");
            ++launched;
        }
        if (!ok) {
            while (launched) {
                const char *name = tree->rows[tree->order[--launched]].name;
                process_service_stop(name);
                (void)process_service_forget(name);
            }
        }
    }
    (void)kfree(tree);
    return ok;
}
static void service_command(const char *p)
{
    char action[8], name[SERVICE_NAME_MAX + 1];
    space(&p);
    if (!*p) {
        process_service_info(NULL);
        return;
    }
    if (word(&p, action, sizeof(action)) != 1) { goto usage; }
    if (same(action, "roll")) {
        char old[SERVICE_NAME_MAX + 1], port_text[6];
        unsigned port;
        struct app_args args;
        if (word(&p, old, sizeof(old)) != 1 || word(&p, name, sizeof(name)) != 1 ||
            word(&p, port_text, sizeof(port_text)) != 1 || !app_args_uint(port_text, 65535, &port) ||
            !app_args_parse(p, &args)) {
            goto usage;
        }
        console_write(
            process_service_roll(old, name, port, &args) ? "Service rollout staged.\n" : "Service rollout refused.\n");
        return;
    }
    if (same(action, "start")) {
        struct service_spec row = {0};
        if (!service_parse(p, &row)) { goto usage; }
        console_write(service_start(&row) ? "Service started.\n" : "Service start refused.\n");
        return;
    }
    if (same(action, "sched")) {
        char period[6], budget[6];
        unsigned seconds, limit;
        struct service_spec row = {0};
        if (word(&p, period, sizeof(period)) != 1 || word(&p, budget, sizeof(budget)) != 1 ||
            !app_args_uint(period, 86400, &seconds) || !app_args_uint(budget, 300, &limit) || !seconds || !limit ||
            limit > seconds || !service_parse(p, &row) || !row.named) {
            goto usage;
        }
        row.limits.interval_seconds = seconds;
        row.limits.budget_seconds = limit;
        console_write(service_start(&row) ? "Maintenance service scheduled.\n" : "Maintenance schedule refused.\n");
        return;
    }
    if (same(action, "boot")) {
        char path[RAMFS_PATH_MAX], canonical[RAMFS_PATH_MAX];
        bool directory;
        if (word(&p, path, sizeof(path)) != 1) { goto usage; }
        space(&p);
        if (*p || path[0] != '/') { goto usage; }
        bool ready = vfs_resolve("/", path, canonical, &directory) == FS_OK && !directory && service_boot(canonical);
        console_write(ready ? "Service tree started.\n" : "Service tree refused.\n");
        return;
    }
    int have_name = word(&p, name, sizeof(name));
    space(&p);
    if (*p || have_name < 0) { goto usage; }
    const char *target = have_name ? name : NULL;
    if (same(action, "list") && !target) {
        process_service_list();
        return;
    }
    if (same(action, "matrix") && !target) {
        process_service_matrix();
        return;
    }
    if (same(action, "status")) {
        process_service_info(target);
        return;
    }
    if (same(action, "stop")) {
        process_service_stop(target);
        process_service_info(target);
        return;
    }
    if (same(action, "forget")) {
        console_write(process_service_forget(target) ? "Service forgotten.\n" : "Service forget refused.\n");
        return;
    }
    if (same(action, "restart")) {
        console_write(process_service_restart(target) ? "Service restarted.\n" : "Service restart refused.\n");
        return;
    }
usage:
    console_write(
        "Usage: svc | svc list | svc status|stop|restart|forget [NAME]\n"
        "       svc boot /PATH\n"
        "       svc roll OLD CANDIDATE PORT ELF [arguments]\n"
        "       svc matrix\n"
        "       svc sched INTERVAL_SECONDS BUDGET_SECONDS -n NAME [options] ELF [arguments]\n"
        "       svc start [-n NAME [-d DEPENDENCY]] [-m MASK] [-u ACCOUNT] [-p TCP_PORT] [-c] [-r RETRIES] [-b primary|secondary ADDRESS] [-L PAGES FDS CPU_MS PERIOD_MS] ELF [arguments]\n");
}
static void capacity_command(const char *arguments)
{
    const char *p = arguments;
    unsigned foreground, services;
    space(&p);
    if (*p) {
        char fg[11], svc[11];
        if (word(&p, fg, sizeof(fg)) != 1 || word(&p, svc, sizeof(svc)) != 1 ||
            !app_args_uint(fg, UINT32_MAX, &foreground) || !app_args_uint(svc, UINT32_MAX, &services)) {
            goto usage;
        }
        space(&p);
        if (*p) { goto usage; }
        if (!process_set_capacity(foreground, services)) {
            console_write("Process capacity change refused. Stop and forget services above the new limit.\n");
            return;
        }
    }
    process_capacity(&foreground, &services);
    console_write("Process capacity: foreground=");
    console_u64(foreground);
    console_write(" services=");
    console_u64(services);
    console_write(" (0 uses available resources)\n");
    return;
usage:
    console_write("Usage: proclimits [FOREGROUND SERVICES] (0 uses available resources)\n");
}
static void page_budget_command(const char *p)
{
    space(&p);
    if (*p) {
        char fg[11], svc[11];
        unsigned foreground, services;
        if (word(&p, fg, sizeof(fg)) != 1 || word(&p, svc, sizeof(svc)) != 1 ||
            !app_args_uint(fg, UINT32_MAX, &foreground) || !app_args_uint(svc, UINT32_MAX, &services)) {
            goto usage;
        }
        space(&p);
        if (*p) { goto usage; }
        if (!process_set_page_budgets(foreground, services)) {
            console_write("Page budget change refused. Limits must cover current charges.\n");
            return;
        }
    }
    process_page_budget_info();
    return;
usage:
    console_write("Usage: procbudget [FOREGROUND_PAGES SERVICE_PAGES] (0 allows any available pages)\n");
}
bool process_command(const char *line)
{
    const char *p = line;
    char verb[16];
    if (word(&p, verb, sizeof(verb)) != 1) { return false; }
    if (same(verb, "svc")) {
        service_command(p);
        return true;
    }
    if (same(verb, "proclimits")) {
        capacity_command(p);
        return true;
    }
    if (same(verb, "procbudget")) {
        page_budget_command(p);
        return true;
    }
    if (same(verb, "vmpressure") || same(verb, "iopark")) {
        bool park = same(verb, "iopark");
        space(&p);
        bool set = *p != 0;
        unsigned low = 0, high = 0;
        char first[11], second[11];
        if (set &&
            (word(&p, first, sizeof(first)) != 1 || !app_args_uint(first, park ? 100 : UINT32_MAX, &low) ||
             (!park &&
              (word(&p, second, sizeof(second)) != 1 || !app_args_uint(second, UINT32_MAX, &high) || high <= low)) ||
             (space(&p), *p))) {
            console_write(park ? "Usage: iopark [0..100]\n" : "Usage: vmpressure [LOW_PAGES HIGH_PAGES]\n");
        } else if (park) {
            process_io_park(low, set);
        } else {
            process_vm_pressure(low, high);
        }
        return true;
    }
    if (same(verb, "oominfo")) {
        space(&p);
        if (*p) {
            console_write("Usage: oominfo\n");
        } else {
            process_oom_info();
        }
        return true;
    }
    if (same(verb, "kernellatency")) {
        space(&p);
        bool reset = p[0] == 'r' && p[1] == 'e' && p[2] == 's' && p[3] == 'e' && p[4] == 't' && !p[5];
        if (*p && !reset) {
            console_write("Usage: kernellatency [reset]\n");
        } else {
            process_latency_info(reset);
        }
        return true;
    }
    if (same(verb, "thp")) {
        char mode[8];
        int n = word(&p, mode, sizeof(mode));
        space(&p);
        if (n > 0 && same(mode, "on") && !*p) {
            user_vm_set_thp(true);
        } else if (n > 0 && same(mode, "off") && !*p) {
            user_vm_set_thp(false);
        } else if (n || *p) {
            console_write("Usage: thp [on|off]\n");
            return true;
        }
        struct user_vm_thp_stats thp = user_vm_thp_stats();
        console_write("Transparent 2 MiB blocks enabled=");
        console_write(thp.enabled ? "yes" : "no");
        console_write(" blocks=");
        console_u64(thp.blocks);
        console_write(" splits=");
        console_u64(thp.splits);
        console_write(" fallbacks=");
        console_u64(thp.fallbacks);
        console_write(" collapses=");
        console_u64(thp.collapses);
        console_write(" reclaim_splits=");
        console_u64(thp.reclaim_splits);
        console_write("\n");
        return true;
    }
    if (same(verb, "vmaudit")) {
        space(&p);
        if (*p) {
            console_write("Usage: vmaudit\n");
        } else {
            process_vm_audit();
        }
        return true;
    }
    if (same(verb, "asidinfo")) {
        space(&p);
        if (*p) {
            console_write("Usage: asidinfo\n");
        } else {
            process_asid_info();
        }
        return true;
    }
    if (same(verb, "elfshare")) {
        space(&p);
        if (*p) {
            console_write("Usage: elfshare\n");
        } else {
            process_elf_share_info();
        }
        return true;
    }
    if (same(verb, "forkinfo")) {
        space(&p);
        if (*p) {
            console_write("Usage: forkinfo\n");
        } else {
            process_fork_info();
        }
        return true;
    }
    if (same(verb, "timerobjects")) {
        space(&p);
        if (*p) {
            console_write("Usage: timerobjects\n");
            return true;
        }
        console_write("Timer objects: ");
        console_u64(user_timers_count());
        console_write("/");
        console_u64(UOS_TIMER_MAX);
        console_write("\n");
        return true;
    }
    if (same(verb, "waitinfo")) {
        space(&p);
        if (*p) {
            console_write("Usage: waitinfo\n");
        } else {
            process_wait_info();
        }
        return true;
    }
    if (same(verb, "proclog")) {
        space(&p);
        if (*p) {
            console_write("Usage: proclog\n");
        } else {
            process_events_report();
        }
        return true;
    }
    if (same(verb, "sha256") || same(verb, "runio") || same(verb, "run") || same(verb, "pipe") ||
        same(verb, "pipeio") || same(verb, "status") || same(verb, "exec") || same(verb, "path") || same(verb, "env") ||
        same(verb, "getenv") || same(verb, "setenv") || same(verb, "unsetenv") || same(verb, "profile") ||
        same(verb, "runlim") || same(verb, "policy")) {
        console_write("Shell command: use appshell and wait for user:/$ (timerstart first if stopped).\n");
        return true;
    }
    if (same(verb, "appvts")) {
        space(&p);
        if (*p) {
            console_write("Usage: appvts\n");
            return true;
        }
        (void)process_shell_vts();
        return true;
    }
    if (same(verb, "appshell") || same(verb, "appsmpshell")) {
        space(&p);
        if (*p) {
            console_write("Usage: appshell | appsmpshell\n");
            return true;
        }
        if (same(verb, "appsmpshell")) {
            (void)process_shell_multi();
        } else {
            (void)process_shell();
        }
        return true;
    }
    if (same(verb, "appterm")) {
        char number[5];
        unsigned seconds = 0;
        struct app_args args;
        if (word(&p, number, sizeof(number)) != 1 || !app_args_uint(number, 3600, &seconds) || !seconds ||
            !app_args_parse(p, &args)) {
            goto term_usage;
        }
        (void)process_terminal(&args, seconds);
        return true;
    term_usage:
        console_write("Usage: appterm <1..3600 seconds> <ELF> [arguments]\n");
        return true;
    }
    if (same(verb, "appexec")) {
        struct app_args args;
        if (!app_args_parse(p, &args)) {
            console_write(
                "Usage: appexec <ELF> [arguments]; max 8 words/511 input bytes, quotes and backslash supported.\n");
        } else {
            (void)process_exec(&args);
        }
        return true;
    }
    if (same(verb, "tooltest")) {
        space(&p);
        if (*p) {
            console_write("Usage: tooltest\n");
            return true;
        }
        console_write(
            process_tools_test() ? "PASS: user arguments, private cwd, metadata, sleep/wake, idle resume and cleanup.\n"
                                 : "FAIL: user tools test.\n");
        return true;
    }
    if (same(verb, "appinfo") || same(verb, "apptest")) {
        space(&p);
        if (*p) {
            console_write("Usage: appinfo | apptest\n");
            return true;
        }
        if (same(verb, "appinfo")) {
            process_info();
        } else {
            console_write(
                process_test()
                    ? "PASS: EL0 applications, isolated memory, checked syscalls, preemption, contained faults/timeouts and resource cleanup.\n"
                    : "FAIL: EL0 application test.\n");
        }
        return true;
    }
    if (app_file_command(verb, p) || package_command(verb, p)) { return true; }
    bool multi = same(verb, "appmulti");
    if (!multi && !same(verb, "apprun")) { return false; }
    unsigned seconds = PROCESS_BATCH_SECONDS;
    if (multi && take_option(&p, 't')) {
        char number[3];
        if (word(&p, number, sizeof(number)) != 1 || !app_args_uint(number, PROCESS_MULTI_MAX_SECONDS, &seconds) ||
            !seconds) {
            goto usage;
        }
    }
    unsigned repeat = 1;
    if (take_option(&p, 'n')) {
        char number[11];
        if (word(&p, number, sizeof(number)) != 1 || !app_args_uint(number, UINT32_MAX, &repeat) || !repeat) {
            goto usage;
        }
    }
    unsigned count = 0;
    char requested[RAMFS_PATH_MAX];
    const char *scan = p;
    int found;
    while ((found = word(&scan, requested, sizeof(requested))) > 0) { ++count; }
    unsigned limit, service_slots;
    process_capacity(&limit, &service_slots);
    if (found < 0 || !count || (limit && (uint64_t)count + repeat - 1 > limit) ||
        (multi && (uint64_t)count + repeat <= 2)) {
        goto usage;
    }
    const char **arguments = kcalloc(count, sizeof(*arguments));
    char (*paths)[RAMFS_PATH_MAX] = kcalloc(count, sizeof(*paths));
    if (!arguments || !paths) {
        console_write("App path allocation exhausted.\n");
    } else {
        unsigned i = 0;
        for (; i < count; ++i) {
            (void)word(&p, requested, sizeof(requested));
            bool directory;
            enum fs_result r = vfs_resolve(filesystem_cwd(), requested, paths[i], &directory);
            if (r != FS_OK || directory) {
                failure(r == FS_OK ? FS_IS_DIR : r);
                break;
            }
            arguments[i] = paths[i];
        }
        if (i == count) { (void)process_run_repeated(arguments, count, repeat, seconds, multi); }
    }
    (void)kfree(paths);
    (void)kfree(arguments);
    return true;
usage:
    console_write(
        multi ? "Usage: appmulti [-t 1..30] [-n COUNT] ELF [more paths]\n"
              : "Usage: apprun [-n COUNT] ELF [more paths]\n");
    console_write("-n repeats the first ELF. Use proclimits to check the foreground limit.\n");
    return true;
}
