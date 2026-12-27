/* Original serial EL0 shell. All filesystem/terminal work crosses SVC;
 * builtins execute in this process, with no kernel command interpreter calls. */
#include "user.h"
#include "app_args.h"
/* Keep repeated console setup out of the command dispatcher. */
#if __has_attribute(noclone)
#define SHELL_NOINLINE __attribute__((noinline, noclone))
#else
#define SHELL_NOINLINE __attribute__((noinline))
#endif
static SHELL_NOINLINE void print(const char *text) { (void)uos_puts(text); }
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool monitor_command(const char *line, const char *names)
{
    while (*line == ' ' || *line == '\t') { ++line; }
    while (*names) {
        const char *name = names, *word = line;
        while (*name && *name == *word) {
            ++name;
            ++word;
        }
        if (!*name && (!*word || *word == ' ' || *word == '\t')) { return true; }
        while (*name++) {}
        names = name;
    }
    return false;
}
static bool monitor_hint(const char *line)
{
    bool network = monitor_command(line, "netup\0netping\0netrenew\0netinfo\0netdown\0networktest\0");
    if (!network &&
        !monitor_command(
            line,
            "smpstart\0smpinfo\0smptest\0smpfault\0smpstop\0smppark\0"
            "smpsubmit\0smpwait\0smpcancel\0smpirq\0smpipi\0smptlb\0smpqueue\0smplock\0"
            "smpmem\0smpmeminfo\0cpustate\0meminfo\0fileinfo\0storagetest\0datacheck\0datarepair\0ethup\0ethdown\0ethtcpup\0storagebench\0")) {
        return false;
    }
    print("Type exit, then run this command at the > monitor prompt.");
    print(network ? " EL0: networktest el0 (lowercase L).\n" : "\n");
    return true;
}
enum shell_command {
    CMD_OTHER = 0,
    CMD_JOBS,
    CMD_STOP,
    CMD_STATUS,
    CMD_EXIT,
    CMD_HELP,
    CMD_FG,
    CMD_PATH,
    CMD_GETENV,
    CMD_ENV,
    CMD_SETENV,
    CMD_UNSETENV,
    CMD_PROFILE,
    CMD_EXEC,
    CMD_RUN,
    CMD_RUNIO,
    CMD_PIPE,
    CMD_PIPEIO,
    CMD_BG,
    CMD_BGIO,
    CMD_CP,
    CMD_MV,
    CMD_REPLACE,
    CMD_STAT,
    CMD_SYNC,
    CMD_SHA256,
    CMD_PWD,
    CMD_CD,
    CMD_LS,
    CMD_CAT,
    CMD_ECHO,
    CMD_WRITE,
    CMD_MKDIR,
    CMD_RM,
    CMD_RMDIR,
    CMD_SOURCE,
    CMD_HISTORY,
    CMD_SCHED,
    CMD_WAITALL,
    CMD_STOPALL,
    CMD_VMSTAT,
    CMD_POLICY,
    CMD_RUNLIM,
    CMD_EXPORT,
    CMD_ALIAS,
    CMD_UNALIAS,
    CMD_REFLINK,
    CMD_SNAPSHOT,
    CMD_CHECKPOINT,
    CMD_RESTORE
};
static const char command_names[] = "jobs\0"
                                    "stop\0"
                                    "status\0"
                                    "exit\0"
                                    "help\0"
                                    "fg\0"
                                    "path\0"
                                    "getenv\0"
                                    "env\0"
                                    "setenv\0"
                                    "unsetenv\0"
                                    "profile\0"
                                    "exec\0"
                                    "run\0"
                                    "runio\0"
                                    "pipe\0"
                                    "pipeio\0"
                                    "bg\0"
                                    "bgio\0"
                                    "cp\0"
                                    "mv\0"
                                    "replace\0"
                                    "stat\0"
                                    "sync\0"
                                    "sha256\0"
                                    "pwd\0"
                                    "cd\0"
                                    "ls\0"
                                    "cat\0"
                                    "echo\0"
                                    "write\0"
                                    "mkdir\0"
                                    "rm\0"
                                    "rmdir\0"
                                    "source\0"
                                    "history\0"
                                    "sched\0"
                                    "waitall\0"
                                    "stopall\0"
                                    "vmstat\0"
                                    "policy\0"
                                    "runlim\0"
                                    "export\0"
                                    "alias\0"
                                    "unalias\0"
                                    "reflink\0"
                                    "snapshot\0"
                                    "checkpoint\0"
                                    "restore\0";
_Static_assert(sizeof(command_names) <= UOS_LINE_COMMAND_MAX, "shell completion table fits the terminal ABI");
static unsigned command_kind(const char *cmd)
{
    const char *name = command_names;
    unsigned kind = 1;
    while (*name) {
        if (same(cmd, name)) { return kind; }
        while (*name++) {}
        ++kind;
    }
    return CMD_OTHER;
}
static void number(uint64_t n)
{
    char text[20];
    unsigned at = 0;
    do {
        text[at++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (at) { uos_write(text + --at, 1); }
}
static bool expand_value(const char *name, char *out, size_t capacity, void *context)
{
    if (same(name, "?")) {
        char digits[20];
        unsigned n = 0;
        uint64_t value = *(const uint64_t *)context;
        do {
            digits[n++] = (char)('0' + value % 10);
            value /= 10;
        } while (value);
        if (capacity <= n) { return false; }
        for (unsigned i = 0; i < n; ++i) { out[i] = digits[n - i - 1]; }
        out[n] = 0;
        return true;
    }
    int64_t r = uos_getenv(name, out, capacity);
    if (r == UOS_ENOENT) {
        out[0] = 0;
        return true;
    }
    return r >= 0;
}
static void words(struct app_args *out, const struct app_args *in, unsigned first, unsigned end)
{
    unsigned char *p = (unsigned char *)out;
    for (size_t i = 0; i < sizeof(*out); ++i) { p[i] = 0; }
    for (unsigned i = first; i < end; ++i) {
        const char *word = in->bytes + in->offset[i];
        out->offset[out->count++] = out->used;
        do {
            out->bytes[out->used++] = *word;
        } while (*word++);
    }
}
static int64_t program(struct app_args *args)
{
    const char *name = args->bytes;
    size_t n = uos_length(name);
    int extension = 0;
    if (same(name, "su")) {
        name = "login";
        n = 5;
    }
    for (size_t i = 0; i < n; ++i) {
        if (name[i] == '/') { return 0; }
        if (name[i] == '.') { extension = 1; }
    }
    char search[APP_ENV_VALUE_BYTES];
    if (!n || uos_getenv("PATH", search, sizeof(search)) < 0) { return UOS_ENOENT; }
    const char *dir = search;
    while (*dir) {
        const char *prefix = dir;
        size_t span = 0;
        while (*dir && *dir != ':') {
            ++dir;
            ++span;
        }
        if (*dir) { ++dir; }
        /* Empty/relative entries do not implicitly trust the current cwd. */
        if (!span || prefix[0] != '/') { continue; }
        for (unsigned suffix = 0; suffix < (extension ? 1u : 2u); ++suffix) {
            char path[256];
            size_t at = 0;
            if (span + 1 + n + (suffix ? 4u : 0u) >= sizeof(path)) { continue; }
            while (at < span) {
                path[at] = prefix[at];
                ++at;
            }
            if (path[at - 1] != '/') { path[at++] = '/'; }
            for (size_t i = 0; i < n; ++i) { path[at++] = name[i]; }
            if (suffix) {
                path[at++] = '.';
                path[at++] = 'e';
                path[at++] = 'l';
                path[at++] = 'f';
            }
            path[at] = 0;
            struct uos_entry entry;
            if (uos_stat(path, &entry) || entry.type != UOS_FILE) { continue; }
            struct app_args resolved = {0};
            resolved.count = args->count;
            resolved.used = (unsigned)at + 1;
            for (size_t i = 0; i <= at; ++i) { resolved.bytes[i] = path[i]; }
            for (unsigned i = 1; i < args->count; ++i) {
                const char *arg = args->bytes + args->offset[i];
                size_t bytes = uos_length(arg) + 1;
                if (bytes > sizeof(resolved.bytes) - resolved.used) { return UOS_ERROR; }
                resolved.offset[i] = resolved.used;
                for (size_t j = 0; j < bytes; ++j) { resolved.bytes[resolved.used++] = arg[j]; }
            }
            *args = resolved;
            return 0;
        }
    }
    return UOS_ENOENT;
}
static bool command_mode(void)
{
    char option[16];
    int64_t count = uos_argc();
    return (count == 2 || count == 3) && uos_arg(1, option, sizeof(option)) >= 0 &&
        (count == 2 ? same(option, "--stream") : same(option, "-c"));
}
static void job_result(int64_t code, int piping, uint64_t *last_status)
{
    *last_status = code < 0 ? 127 : (uint64_t)code;
    if (command_mode()) { return; }
    if (code < 0) {
        print("shell: launch/wait failed\n");
    } else {
        print(piping ? "pipeline exit=" : "child exit=");
        number(*last_status);
        print("\n");
    }
}
static SHELL_NOINLINE unsigned terminal_tool(const char *path)
{
    char lower[20];
    size_t n = uos_length(path);
    if (n >= sizeof(lower)) { return 0; }
    for (size_t i = 0; i < n; ++i) { lower[i] = (char)(path[i] | 32); }
    lower[n] = 0;
    return same(lower, "/boot/edit.elf") || same(lower, "/boot/more.elf") || same(lower, "/boot/top.elf") ||
            same(lower, "/boot/ukv.elf") || same(lower, "/boot/ourvm.elf") || same(lower, "/boot/udbg.elf") ||
            same(lower, "/boot/umux.elf") || same(lower, "/boot/ubrowse.elf") || same(lower, "/boot/uchat.elf")
        ? UOS_SPAWN_TERMINAL_IDLE
        : 0;
}
static unsigned timeout(const char *s)
{
    unsigned n = 0;
    for (unsigned i = 0; s[i]; ++i) {
        if (s[i] < '0' || s[i] > '9' || n > UOS_SPAWN_TIMEOUT_MAX) { return 0; }
        n = n * 10 + (unsigned)(s[i] - '0');
    }
    return n <= UOS_SPAWN_TIMEOUT_MAX ? n : 0;
}
enum { JOB_LIMIT = UOS_JOB_MAX };
static unsigned job_count(const uint64_t jobs[JOB_LIMIT])
{
    unsigned count = 0;
    for (unsigned i = 0; i < JOB_LIMIT; ++i) { count += jobs[i] != 0; }
    return count;
}
static unsigned job_slot(const uint64_t jobs[JOB_LIMIT], uint64_t pid)
{
    unsigned slot = 0;
    while (slot < JOB_LIMIT && jobs[slot] != pid) { ++slot; }
    return slot;
}
static int64_t record_stopped(int64_t pid, uint64_t jobs[JOB_LIMIT])
{
    if (pid < 0) { return pid; }
    unsigned slot = job_slot(jobs, 0);
    if (slot == JOB_LIMIT) {
        (void)uos_child_cancel((uint64_t)pid);
        return uos_wait((uint64_t)pid);
    }
    jobs[slot] = (uint64_t)pid;
    print("job pid=");
    number((uint64_t)pid);
    print(" stopped\n");
    return 148;
}
static int64_t foreground_wait(int64_t pid, uint64_t jobs[JOB_LIMIT])
{
    if (pid < 0) { return pid; }
    int64_t code = uos_wait((uint64_t)pid);
    return code == UOS_ESTOPPED ? record_stopped(pid, jobs) : code;
}
static int64_t pipeline_result(int64_t code, uint64_t jobs[JOB_LIMIT])
{
    if (code != UOS_ESTOPPED) { return code; }
    return record_stopped(uos_call2(UOS_SYS_TERMINAL, UOS_TERMINAL_PIPE_JOB, 0), jobs);
}
static uint64_t job_pid(const char *text)
{
    uint64_t n = 0;
    for (; *text; ++text) {
        unsigned digit = (unsigned)(*text - '0');
        if (digit > 9 || n > (UINT64_MAX - digit) / 10) { return 0; }
        n = n * 10 + digit;
    }
    return n;
}
static __attribute__((noinline)) unsigned vmstat_command(const struct app_args *args)
{
    uint64_t pid = 0;
    if (args->count > 2 || (args->count == 2 && !(pid = job_pid(args->bytes + args->offset[1])))) {
        print("Usage: vmstat [PID]\n");
        return 2;
    }
    struct uos_vm_info info;
    if (uos_vm_info(pid, &info) || info.count > UOS_VM_MAX_REGIONS) {
        print("vmstat: process unavailable\n");
        return 1;
    }
    print("vm pid=");
    number(info.pid);
    print(" pages=");
    number(info.pages);
    print("/");
    number(info.page_limit);
    print(" regions=");
    number(info.count);
    print("\n");
    for (unsigned i = 0; i < info.count; ++i) {
        const struct uos_vm_entry *e = &info.entries[i];
        print(e->flags & UOS_VM_FILE_BACKED ? "file" : "anonymous");
        print(e->flags & UOS_VM_PEER ? " peer" : e->flags & UOS_VM_SHARED ? " shared" : " private");
        print(" bytes=");
        number(e->bytes);
        print(" pages=");
        number(e->pages);
        print(e->rights & UOS_WRITE ? " rights=rw" : " rights=r");
        print(e->ceiling & UOS_WRITE ? " ceiling=rw\n" : " ceiling=r\n");
    }
    return 0;
}
static unsigned policy_command(const struct app_args *args)
{
    uint64_t pid = 0;
    if (args->count > 2 || (args->count == 2 && !(pid = job_pid(args->bytes + args->offset[1])))) {
        print("Usage: policy [PID]\n");
        return 2;
    }
    int64_t mask = uos_policy_get(pid);
    if (mask < 0) {
        print("policy: process unavailable\n");
        return 1;
    }
    print("policy mask=");
    number((uint64_t)mask);
    print("\n");
    return 0;
}
static __attribute__((noinline)) void run_limited(const struct app_args *args, uint64_t *status)
{
    unsigned mask;
    if (args->count < 3 || !app_args_uint(args->bytes + args->offset[1], UOS_POLICY_ALL, &mask)) {
        *status = 2;
        print("Usage: runlim MASK PROGRAM [args]\n");
        return;
    }
    struct app_args command;
    words(&command, args, 2, args->count);
    if (program(&command)) {
        *status = 127;
        print("shell: program not found\n");
        return;
    }
    int64_t pid = uos_spawn_limited(&command, 30, 0, 0, mask);
    if (pid == UOS_EACCES) {
        *status = 1;
        print("runlim: launch refused by policy\n");
        return;
    }
    job_result(pid < 0 ? pid : uos_wait((uint64_t)pid), 0, status);
}
static unsigned scheduling_command(const struct app_args *args)
{
    uint64_t pid = 0;
    if (args->count > 3 || (args->count > 1 && !(pid = job_pid(args->bytes + args->offset[1])))) { goto usage; }
    if (args->count == 3) {
        const char *priority = args->bytes + args->offset[2];
        unsigned quantum = same(priority, "low") ? UOS_SCHED_LOW
            : same(priority, "normal")           ? UOS_SCHED_NORMAL
            : same(priority, "high")             ? UOS_SCHED_HIGH
                                                 : 0;
        if (!quantum) { goto usage; }
        if (uos_sched_set(pid, quantum)) {
            print("sched: priority change refused\n");
            return 1;
        }
    }
    struct uos_sched_info info;
    if (uos_sched_get(pid, &info)) {
        print("sched: process unavailable\n");
        return 1;
    }
    const char *level = info.quantum_ticks == UOS_SCHED_LOW ? "low"
        : info.quantum_ticks == UOS_SCHED_HIGH              ? "high"
                                                            : "normal";
    print("pid=");
    number(info.pid);
    print(" priority=");
    print(level);
    print(" quantum_ticks=");
    number(info.quantum_ticks);
    print(" user_ticks=");
    number(info.user_ticks);
    print(" ready_ticks=");
    number(info.ready_ticks);
    print("\n");
    return 0;
usage:
    print("Usage: sched [PID [low|normal|high]]\n");
    return 2;
}
/* Task 574: with a controlling terminal, every job leads its own process
 * group, and the terminal belongs to the foreground job's group while it
 * runs; a background job that reads the terminal stops with SIGTTIN. */
static bool job_control;
static unsigned job_flags(bool background)
{ return job_control ? UOS_SPAWN_PGROUP | (background ? 0 : UOS_SPAWN_FOREGROUND) : 0; }
static void terminal_back(void)
{
    if (job_control) { (void)uos_tcsetpgrp((uint64_t)uos_getpgid(0)); }
}
static int64_t collect_job(uint64_t *pid)
{
    int64_t result = uos_wait(*pid);
    if (result >= 0) { *pid = 0; }
    return result;
}
static unsigned collect_jobs(uint64_t jobs[JOB_LIMIT], bool cancel)
{
    bool failed = false;
    if (cancel) {
        for (unsigned i = 0; i < JOB_LIMIT; ++i) {
            if (jobs[i] && uos_child_cancel(jobs[i])) { failed = true; }
        }
    }
    unsigned status = 0;
    for (unsigned i = 0; i < JOB_LIMIT; ++i) {
        uint64_t pid = jobs[i];
        if (!pid) { continue; }
        int64_t result = collect_job(&jobs[i]);
        if (result < 0) {
            failed = true;
            continue;
        }
        print("job pid=");
        number(pid);
        print(" exit=");
        number((uint64_t)result);
        print("\n");
        if (!cancel && !status) { status = (unsigned)result; }
    }
    if (failed) {
        print("shell: job collection failed\n");
        return 1;
    }
    return status;
}
static void job_command(unsigned kind, uint64_t jobs[JOB_LIMIT], const char *selector, uint64_t *status)
{
    unsigned count = job_count(jobs);
    if (!count) {
        print("No background job.\n");
        *status = (kind == CMD_FG || kind == CMD_STOP);
        return;
    }
    if (kind == CMD_WAITALL || kind == CMD_STOPALL) {
        *status = collect_jobs(jobs, kind == CMD_STOPALL);
        return;
    }
    if (kind == CMD_JOBS) {
        for (unsigned i = 0; i < JOB_LIMIT; ++i) {
            if (!jobs[i]) { continue; }
            struct uos_child_info info;
            if (uos_child_poll(jobs[i], &info)) {
                *status = 1;
                print("shell: job error\n");
                return;
            }
            print("job pid=");
            number(jobs[i]);
            print(info.finished ? " done code=" : info.state == UOS_PROCESS_STOPPED ? " stopped" : " pending");
            if (info.finished) { number((unsigned)info.exit_code); }
            print("\n");
        }
        return;
    }
    if (!selector && count > 1) {
        *status = 2;
        print("shell: specify a job PID\n");
        return;
    }
    unsigned slot = 0;
    if (selector) {
        uint64_t id = job_pid(selector);
        slot = id ? job_slot(jobs, id) : JOB_LIMIT;
    } else {
        while (!jobs[slot]) { ++slot; }
    }
    if (slot == JOB_LIMIT) {
        *status = 1;
        print("shell: unknown job PID\n");
        return;
    }
    uint64_t *pid = &jobs[slot];
    if (kind == CMD_STOP && uos_child_cancel(*pid)) {
        *status = 1;
        print("shell: job error\n");
        return;
    }
    if (kind == CMD_FG && job_control) { (void)uos_tcsetpgrp(*pid); }
    if (kind == CMD_FG || kind == CMD_BG) {
        struct uos_child_info info;
        if (uos_child_poll(*pid, &info) || (info.state == UOS_PROCESS_STOPPED && uos_signal_send(*pid, UOS_SIGCONT))) {
            *status = 1;
            print("shell: cannot resume job\n");
            terminal_back();
            return;
        }
        if (kind == CMD_BG) { return; }
    }
    int64_t result = collect_job(pid);
    terminal_back();
    if (result == UOS_ESTOPPED) {
        print("job pid=");
        number(*pid);
        print(" stopped\n");
        result = 148;
    }
    job_result(result, 0, status);
}
static int list(const char *path)
{
    struct uos_entry e;
    if (uos_stat(path, &e)) { return 1; }
    if (e.type == UOS_FILE) {
        number(e.bytes);
        print(" ");
        print(path);
        print("\n");
        return 0;
    }
    for (unsigned i = 0; i <= UOS_DIRECTORY_ENTRIES; ++i) {
        int64_t r = uos_readdir(path, i, &e);
        if (r < 0) { return 1; }
        if (!r) { return 0; }
        print(e.type == UOS_DIRECTORY ? "d " : "f ");
        if (e.type == UOS_FILE) {
            number(e.bytes);
            print(" ");
        }
        print(e.name);
        print(e.type == UOS_DIRECTORY ? "/\n" : "\n");
    }
    return 1;
}
static int cat(const char *path)
{
    char data[512];
    int64_t h = uos_open(path, UOS_READ);
    if (h < 0) { return 1; }
    int result = 0;
    for (;;) {
        int64_t n = uos_read((uint64_t)h, data, sizeof(data));
        if (n < 0) {
            result = 1;
            break;
        }
        if (!n) { break; }
        if (uos_write(data, (size_t)n) != n) {
            result = 1;
            break;
        }
    }
    if (uos_close((uint64_t)h)) { result = 1; }
    print("\n");
    return result;
}
static int environment(const char *key)
{
    if (key) {
        char value[APP_ENV_VALUE_BYTES];
        if (uos_getenv(key, value, sizeof(value)) < 0) { return 1; }
        print(value);
        print("\n");
        return 0;
    }
    struct app_env_entry entry;
    for (unsigned i = 0; i < APP_ENV_LIMIT; ++i) {
        int64_t r = uos_env_entry(i, &entry);
        if (r < 0) { return 1; }
        if (!r) { break; }
        print(entry.name);
        print("=");
        print(entry.value);
        print("\n");
    }
    return 0;
}
enum {
    SHELL_LINE_BYTES = 128,
    COMMAND_LIMIT = 8,
    SCRIPT_BYTES = 4096,
    SCRIPT_LINES = 32,
    HISTORY_LIMIT = 16,
    ALIAS_LIMIT = 8,
    ALIAS_BYTES = 64
};
_Static_assert(HISTORY_LIMIT *SHELL_LINE_BYTES <= 4096, "history must fit in one private page");
enum list_operator { LIST_ALWAYS, LIST_AND, LIST_OR };
struct command_list {
    unsigned count;
    struct {
        char *text;
        enum list_operator op;
    } entries[COMMAND_LIMIT];
};
struct shell_history {
    uint64_t last;
    unsigned count;
    char (*lines)[SHELL_LINE_BYTES];
};
struct shell_state {
    uint64_t status, jobs[JOB_LIMIT];
    bool exiting, sourcing, history_used;
    struct shell_history history;
    struct {
        char name[APP_ENV_NAME_BYTES], value[ALIAS_BYTES];
    } aliases[ALIAS_LIMIT];
    char **script;
    unsigned script_count, script_next;
};

/* Task 579: save a stopped job of this shell. */
static SHELL_NOINLINE void checkpoint_job(struct shell_state *state, const char *pid_text, const char *path)
{
    static const char *const reasons[] = {
        "",
        "the job is running; stop it with Ctrl+Z first",
        "the process has threads",
        "the process has children",
        "the process holds a socket, which cannot be saved",
        "a descriptor of this kind cannot be saved",
        "a pipe holds unread data",
        "file-backed, shared or swapped memory cannot be saved",
        "redirected or piped streams cannot be saved",
        "the process is in a signal handler",
        "position-independent programs cannot be restored",
        "the process is too large to save"};
    uint64_t pid = job_pid(pid_text);
    struct uos_checkpoint_report report = {0};
    int64_t r = pid && job_slot(state->jobs, pid) != JOB_LIMIT ? uos_checkpoint(pid, path, &report) : UOS_ECHILD;
    state->status = r != 0;
    if (!r) {
        print("checkpoint saved pid=");
        number(pid);
        print(" pages=");
        number(report.pages);
        print(" bytes=");
        number(report.bytes);
        print("\n");
        return;
    }
    print("checkpoint: ");
    if (r == UOS_ECHILD) {
        print("not a job of this shell\n");
    } else if (report.reason && report.reason < sizeof(reasons) / sizeof(*reasons)) {
        print(reasons[report.reason]);
        if (report.reason == UOS_CKPT_SOCKET || report.reason == UOS_CKPT_DESCRIPTOR ||
            report.reason == UOS_CKPT_PIPE_DATA) {
            print(" (descriptor ");
            number(report.slot);
            print(")");
        }
        print("\n");
    } else {
        print("failed\n");
    }
}
static void copy_line(char *out, const char *text)
{
    while ((*out++ = *text++)) {}
}

static const char *group_end(const char *open)
{
    unsigned depth = 1;
    char quotes[COMMAND_LIMIT] = {0};
    for (const char *p = open + 1; *p; ++p) {
        char c = *p;
        char *quote = &quotes[depth - 1];
        if (c == '\\' && p[1]) {
            ++p;
            continue;
        }
        if (c == *quote) {
            *quote = 0;
            continue;
        }
        if (!*quote && (c == '\'' || c == '"')) {
            *quote = c;
            continue;
        }
        if ((c == '$' && *quote != '\'' && p[1] == '(') || (!*quote && c == '(')) {
            if (depth == COMMAND_LIMIT) { return 0; }
            if (c == '$') { ++p; }
            quotes[depth++] = 0;
        } else if (!*quote && c == ')' && !--depth) {
            return p;
        }
    }
    return 0;
}

static bool add_word(struct app_args *args, const char *word)
{
    size_t bytes = uos_length(word) + 1;
    if (args->count == APP_ARG_LIMIT || bytes > sizeof(args->bytes) - args->used) { return false; }
    args->offset[args->count++] = args->used;
    while (bytes--) { args->bytes[args->used++] = *word++; }
    return true;
}

static bool scratch_path(char *path, char type)
{
    int64_t pid = uos_getpid();
    if (pid <= 0) { return false; }
    copy_line(path, "/tmp/.sh");
    path[8] = type;
    for (unsigned i = 0; i < 16; ++i) { path[9 + i] = "0123456789abcdef"[((uint64_t)pid >> (60 - i * 4)) & 15]; }
    path[25] = 0;
    int64_t fd = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (fd < 0) { return false; }
    if (uos_close((uint64_t)fd)) {
        (void)uos_remove(path, 0);
        return false;
    }
    return true;
}

static bool group_arguments(const char *start, const char *end, struct app_args *args)
{
    char command[SHELL_LINE_BYTES];
    size_t bytes = (size_t)(end - start);
    if (!bytes || bytes >= sizeof(command)) { return false; }
    for (size_t i = 0; i < bytes; ++i) { command[i] = start[i]; }
    command[bytes] = 0;
    *args = (struct app_args){0};
    return add_word(args, "/boot/SHELL.ELF") && add_word(args, "-c") && add_word(args, command);
}
static int64_t launch_group(const char *start, const char *end, const struct uos_stdio *io)
{
    struct app_args args = {0};
    if (!group_arguments(start, end, &args)) { return UOS_ERROR; }
    int64_t pid =
        uos_spawn_ex(&args, 30, io, UOS_SPAWN_INHERIT_STREAMS | (io && io->output[0] ? UOS_SPAWN_STDOUT_APPEND : 0));
    if (pid < 0) { return pid; }
    int64_t code = uos_wait((uint64_t)pid);
    if (code == UOS_ESTOPPED) {
        (void)uos_child_cancel((uint64_t)pid);
        return uos_wait((uint64_t)pid);
    }
    return code;
}

static int64_t capture(const char *start, const char *end, char *out, size_t capacity)
{
    struct uos_stdio io = {0};
    copy_line(io.input, "/dev/null");
    if (!scratch_path(io.output, 'c')) { return UOS_ERROR; }
    int64_t result = UOS_ERROR;
    if (!launch_group(start, end, &io)) {
        int64_t fd = uos_open(io.output, UOS_READ);
        if (fd >= 0) {
            result = uos_read((uint64_t)fd, out, capacity);
            if (uos_close((uint64_t)fd) || result == (int64_t)capacity) { result = UOS_ERROR; }
        }
    }
    if (uos_remove(io.output, 0)) { return UOS_ERROR; }
    return result;
}

static bool substitution(const char *line, char out[APP_ARG_BYTES])
{
    size_t used = 0;
    char quote = 0;
    for (const char *p = line; *p; ++p) {
        char c = *p;
        if (used >= APP_ARG_BYTES - 2) { return false; }
        if (c == '\\' && p[1]) {
            out[used++] = *p++;
            out[used++] = *p;
            continue;
        }
        if (c == '\'' || c == '"') {
            if (!quote || quote == c) { quote = quote ? 0 : c; }
        } else if (c == '$' && quote != '\'' && p[1] == '(') {
            char data[APP_ARG_BYTES];
            const char *end = group_end(p + 1);
            int64_t n = end ? capture(p + 2, end, data, sizeof(data)) : UOS_ERROR;
            if (n < 0) { return false; }
            while (n > 0 && (data[n - 1] == '\n' || data[n - 1] == '\r')) { --n; }
            for (int64_t i = 0; i < n; ++i) {
                c = data[i];
                if (c == '\r' || c == '\n' || c == '\t') { c = ' '; }
                if ((unsigned char)c < 32 || (unsigned char)c > 126 || used >= APP_ARG_BYTES - 2) { return false; }
                if (quote || c != ' ') { out[used++] = '\\'; }
                out[used++] = c;
            }
            p = end;
            continue;
        }
        out[used++] = c;
    }
    out[used] = 0;
    return true;
}

static bool glob_match(const char *pattern, const unsigned char *magic, const char *name)
{
    if (*name == '.' && *pattern != '.') { return false; }
    size_t p = 0, n = 0, star = SIZE_MAX, retry = 0;
    while (name[n]) {
        if (magic[p] && pattern[p] == '*') {
            star = p++;
            retry = n;
        } else if ((magic[p] && pattern[p] == '?') || pattern[p] == name[n]) {
            ++p;
            ++n;
        } else if (star != SIZE_MAX) {
            p = star + 1;
            n = ++retry;
        } else {
            return false;
        }
    }
    while (magic[p] && pattern[p] == '*') { ++p; }
    return !pattern[p];
}

static int name_order(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static bool glob_word(struct app_args *out, const char *word, const unsigned char *magic)
{
    size_t prefix = 0, first = SIZE_MAX;
    for (size_t i = 0; word[i]; ++i) {
        if (word[i] == '/') { prefix = i + 1; }
        if (magic[i] && first == SIZE_MAX) { first = i; }
    }
    if (first == SIZE_MAX || first < prefix || prefix >= sizeof(((struct uos_stdio *)0)->input)) {
        return add_word(out, word);
    }
    char path[sizeof(((struct uos_stdio *)0)->input)], names[APP_ARG_LIMIT][sizeof(((struct uos_entry *)0)->name)];
    if (prefix) {
        for (size_t i = 0; i < prefix; ++i) { path[i] = word[i]; }
        path[prefix] = 0;
    } else {
        copy_line(path, ".");
    }
    unsigned count = 0;
    struct uos_entry entry;
    for (unsigned i = 0; i < UOS_DIRECTORY_ENTRIES && uos_readdir(path, i, &entry) > 0; ++i) {
        if (!glob_match(word + prefix, magic + prefix, entry.name)) { continue; }
        if (count == APP_ARG_LIMIT - out->count) { return false; }
        unsigned slot = count++;
        while (slot && name_order(entry.name, names[slot - 1]) < 0) {
            copy_line(names[slot], names[slot - 1]);
            --slot;
        }
        copy_line(names[slot], entry.name);
    }
    if (!count) { return add_word(out, word); }
    for (size_t i = 0; i < prefix; ++i) { path[i] = word[i]; }
    for (unsigned i = 0; i < count; ++i) {
        if (prefix + uos_length(names[i]) >= sizeof(path)) { return false; }
        copy_line(path + prefix, names[i]);
        if (!add_word(out, path)) { return false; }
    }
    return true;
}

static bool expand_words(struct shell_state *state, const char *text, struct app_args *out, bool aliasable)
{
    char expanded[APP_ARG_BYTES], alias[APP_ARG_BYTES];
    struct app_args args;
    unsigned char magic[APP_ARG_BYTES];
    while (*text == ' ' || *text == '\t') { ++text; }
    for (unsigned i = 0; aliasable && i < ALIAS_LIMIT; ++i) {
        const char *name = state->aliases[i].name, *p = text;
        if (!*name) { continue; }
        while (*name && *name == *p) {
            ++name;
            ++p;
        }
        if (*name || (*p && *p != ' ' && *p != '\t')) { continue; }
        size_t n = uos_length(state->aliases[i].value);
        if (n + uos_length(p) >= sizeof(alias)) { return false; }
        copy_line(alias, state->aliases[i].value);
        copy_line(alias + n, p);
        text = alias;
        break;
    }
    if (!substitution(text, expanded) || !app_args_patterns(expanded, expand_value, &state->status, &args, magic)) {
        return false;
    }
    *out = (struct app_args){0};
    for (unsigned i = 0; i < args.count; ++i) {
        if (!glob_word(out, args.bytes + args.offset[i], magic + args.offset[i])) { return false; }
    }
    return true;
}

static bool shell_name(const char *name)
{
    size_t length = 0;
    for (; *name; ++name, ++length) {
        char c = *name;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (length && c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return length && length < APP_ENV_NAME_BYTES;
}

static unsigned bindings(struct shell_state *state, struct app_args *args, unsigned kind)
{
    if (args->count == 1) {
        if (kind == CMD_EXPORT) { return (unsigned)environment(0); }
        if (kind == CMD_UNALIAS) { return 2; }
        for (unsigned i = 0; i < ALIAS_LIMIT; ++i) {
            if (!state->aliases[i].name[0]) { continue; }
            print(state->aliases[i].name);
            print("=");
            print(state->aliases[i].value);
            print("\n");
        }
        return 0;
    }
    for (unsigned a = 1; a < args->count; ++a) {
        char *name = args->bytes + args->offset[a], *value = name;
        while (*value && *value != '=') { ++value; }
        if (*value == '=') {
            *value++ = 0;
        } else {
            value = 0;
        }
        if (!shell_name(name)) { return 2; }
        if (kind == CMD_EXPORT) {
            char inherited[APP_ENV_VALUE_BYTES];
            if (!value && uos_getenv(name, inherited, sizeof(inherited)) < 0) { return 1; }
            if (uos_setenv(name, value ? value : inherited)) { return 1; }
        } else {
            if (kind == CMD_ALIAS ? !value || !*value || uos_length(value) >= ALIAS_BYTES : value != 0) { return 2; }
            unsigned slot = ALIAS_LIMIT, empty = ALIAS_LIMIT;
            for (unsigned i = 0; i < ALIAS_LIMIT; ++i) {
                if (same(state->aliases[i].name, name)) {
                    slot = i;
                    break;
                }
                if (!state->aliases[i].name[0] && empty == ALIAS_LIMIT) { empty = i; }
            }
            if (kind == CMD_UNALIAS) {
                if (slot == ALIAS_LIMIT) { return 1; }
                state->aliases[slot].name[0] = 0;
            } else {
                if (slot == ALIAS_LIMIT) { slot = empty; }
                if (slot == ALIAS_LIMIT) { return 1; }
                copy_line(state->aliases[slot].name, name);
                copy_line(state->aliases[slot].value, value);
            }
        }
    }
    return 0;
}

static unsigned history_slot(uint64_t id) { return (unsigned)((id - 1) % HISTORY_LIMIT); }

static void history_add(struct shell_history *history, const char *line)
{
    if (!history->lines || history->last == UINT64_MAX) { return; }
    copy_line(history->lines[history_slot(++history->last)], line);
    if (history->count < HISTORY_LIMIT) { ++history->count; }
}

static void history_command(struct shell_state *state, const struct app_args *args)
{
    struct shell_history *history = &state->history;
    state->history_used = true;
    if (!history->lines) {
        state->status = 1;
        print("shell: history storage unavailable\n");
        return;
    }
    if (args->count == 2 && same(args->bytes + args->offset[1], "-c")) {
        char *bytes = (char *)history->lines;
        for (size_t i = 0; i < HISTORY_LIMIT * SHELL_LINE_BYTES; ++i) { bytes[i] = 0; }
        history->count = 0;
        print("History cleared.\n");
    } else if (args->count != 1) {
        state->status = 2;
        print("Usage: history [-c]\n");
    } else if (!history->count) {
        print("History is empty.\n");
    } else {
        uint64_t first = history->last - history->count + 1;
        for (unsigned i = 0; i < history->count; ++i) {
            uint64_t id = first + i;
            number(id);
            print("  ");
            print(history->lines[history_slot(id)]);
            print("\n");
        }
    }
}

/* Recognize standalone !! or ! followed by a decimal ID before expansion. */
static bool history_recall(const struct shell_history *history, const char *text, const char **entry)
{
    if (*text != '!') { return false; }
    const char *p = text + 1;
    uint64_t id = 0;
    if (*p == '!') {
        id = history->last;
        ++p;
    } else {
        if (*p < '0' || *p > '9') { return false; }
        bool overflow = false;
        while (*p >= '0' && *p <= '9') {
            unsigned digit = (unsigned)(*p++ - '0');
            if (id > (UINT64_MAX - digit) / 10) { overflow = true; }
            if (!overflow) { id = id * 10 + digit; }
        }
        if (overflow) { id = 0; }
    }
    while (*p == ' ' || *p == '\t') { ++p; }
    if (*p) { return false; }
    *entry = id && id <= history->last && history->last - id < history->count ? history->lines[history_slot(id)] : 0;
    return true;
}
enum stream_syntax { STREAM_PLAIN, STREAM_VALID, STREAM_INVALID };
struct stream_command {
    char stages[UOS_PIPE_STAGES][SHELL_LINE_BYTES];
    char input[SHELL_LINE_BYTES], output[SHELL_LINE_BYTES];
    unsigned count;
    bool append, heredoc;
};

/* Operators are recognized only in the original text. Leave quote removal
 * and expansion to the same argument parser as ordinary commands. */
static const char *stream_word_end(const char *p)
{
    char quote = 0;
    for (; *p; ++p) {
        char c = *p;
        if (c == '\\' && p[1]) {
            ++p;
            continue;
        }
        bool substitution = c == '$' && quote != '\'' && p[1] == '(';
        if (substitution || (!quote && c == '(')) {
            const char *end = group_end(p + (unsigned)substitution);
            if (end) {
                p = end;
                continue;
            }
        }
        if (c == '\'' || c == '"') {
            if (!quote || quote == c) { quote = quote ? 0 : c; }
        } else if (!quote && (c == ' ' || c == '\t' || c == '|' || c == '<' || c == '>')) {
            break;
        }
    }
    return p;
}

static enum stream_syntax parse_stream(const char *p, struct stream_command *command)
{
    *command = (struct stream_command){.count = 1};
    size_t used[UOS_PIPE_STAGES] = {0};
    char *destination = 0;
    bool operated = false;
    while (*p) {
        char c = *p;
        if (c == ' ' || c == '\t') {
            ++p;
            continue;
        }
        unsigned stage = command->count - 1;
        if (c == '|' || c == '<' || c == '>') {
            operated = true;
            if (destination) { return STREAM_INVALID; }
            if (c == '|') {
                if (command->count == UOS_PIPE_STAGES || !used[stage] || command->output[0]) { return STREAM_INVALID; }
                ++command->count;
            } else {
                destination = c == '<' ? command->input : command->output;
                if (*destination || (c == '<' && stage)) { return STREAM_INVALID; }
                if (c == '>' && p[1] == '>') {
                    command->append = true;
                    ++p;
                }
                if (c == '<' && p[1] == '<') {
                    command->heredoc = true;
                    ++p;
                }
            }
            ++p;
            continue;
        }
        const char *end = stream_word_end(p);
        size_t bytes = (size_t)(end - p);
        if (destination) {
            if (bytes >= SHELL_LINE_BYTES) { return STREAM_INVALID; }
            while (p < end) { *destination++ = *p++; }
            *destination = 0;
            destination = 0;
        } else {
            char *text = command->stages[stage];
            size_t at = used[stage];
            if (at) { text[at++] = ' '; }
            if (bytes >= SHELL_LINE_BYTES - at) { return STREAM_INVALID; }
            while (p < end) { text[at++] = *p++; }
            text[at] = 0;
            used[stage] = at;
        }
    }
    if (!operated) { return STREAM_PLAIN; }
    return destination || !used[command->count - 1] ? STREAM_INVALID : STREAM_VALID;
}

static bool stream_path(struct shell_state *state, const char *text, char *path, size_t capacity)
{
    if (!*text) { return true; }
    struct app_args arg;
    if (!expand_words(state, text, &arg, false) || arg.count != 1 || arg.used > capacity) { return false; }
    for (unsigned i = 0; i < arg.used; ++i) { path[i] = arg.bytes[i]; }
    return true;
}

static bool stream_program(const struct app_args *args)
{
    unsigned kind = command_kind(args->bytes);
    return kind == CMD_OTHER || kind == CMD_ECHO || kind == CMD_CAT || kind == CMD_LS || kind == CMD_PWD;
}

static bool read_heredoc(struct shell_state *state, const char *delimiter, char *path)
{
    struct app_args marker;
    if (!app_args_parse(delimiter, &marker) || marker.count != 1) { return false; }
    char body[SCRIPT_BYTES];
    bool completed = false, good = true;
    size_t bytes = 0;
    for (;;) {
        char line[SHELL_LINE_BYTES];
        const char *text = line;
        if (state->sourcing) {
            if (state->script_next == state->script_count) { break; }
            text = state->script[state->script_next++];
        } else {
            print("heredoc> ");
            if (uos_readline(line, sizeof(line)) < 0) { break; }
        }
        if (same(text, marker.bytes)) {
            completed = true;
            break;
        }
        if (good && path) {
            size_t size = uos_length(text);
            if (size + 1 > sizeof(body) - bytes) {
                good = false;
                continue;
            }
            while (size--) { body[bytes++] = *text++; }
            body[bytes++] = '\n';
        }
    }
    if (!good || !completed) { return false; }
    if (!path) { return true; }
    if (!scratch_path(path, 'h')) { return false; }
    if (uos_replace(path, body, bytes) == (int64_t)bytes) { return true; }
    (void)uos_remove(path, 0);
    path[0] = 0;
    return false;
}

static void execute_stream(struct shell_state *state, const struct stream_command *command)
{
    struct app_args args[UOS_PIPE_STAGES];
    struct uos_stdio io = {0};
    bool piping = command->count > 1;
    if (command->heredoc && !read_heredoc(state, command->input, io.input)) {
        state->status = 2;
        print("shell: incomplete or oversized heredoc\n");
        return;
    }
    unsigned jobs = job_count(state->jobs);
    if ((piping && jobs) || jobs == JOB_LIMIT) {
        state->status = 1;
        print("shell: use fg or stop first\n");
        goto cleanup;
    }
    if ((!command->heredoc && !stream_path(state, command->input, io.input, sizeof(io.input))) ||
        !stream_path(state, command->output, io.output, sizeof(io.output))) {
        state->status = 2;
        print("shell: invalid arguments or redirection path\n");
        goto cleanup;
    }
    for (unsigned i = 0; i < command->count; ++i) {
        const char *text = command->stages[i];
        const char *end = *text == '(' ? group_end(text) : NULL;
        bool valid =
            end && !end[1] ? group_arguments(text + 1, end, &args[i]) : expand_words(state, text, &args[i], true);
        if (!valid) {
            state->status = 2;
            print("shell: invalid arguments or redirection path\n");
            goto cleanup;
        }
        if (!stream_program(&args[i])) {
            state->status = 2;
            print("shell: use runnable programs with | < > >>\n");
            goto cleanup;
        }
        if (program(&args[i])) {
            state->status = 127;
            print("shell: program not found\n");
            goto cleanup;
        }
    }
    int64_t code;
    if (piping) {
        code = pipeline_result(
            uos_pipe_chain(
                args, command->count, 30, &io,
                (command->append ? UOS_PIPE_APPEND : 0) | (command_mode() ? UOS_PIPE_INHERIT_STREAMS : 0)),
            state->jobs);
    } else {
        int64_t pid = uos_spawn_ex(
            args, 30, &io,
            (command->append ? UOS_SPAWN_STDOUT_APPEND : 0) | (command_mode() ? UOS_SPAWN_INHERIT_STREAMS : 0));
        code = foreground_wait(pid, state->jobs);
    }
    job_result(code, piping, &state->status);
cleanup:
    if (command->heredoc && uos_remove(io.input, 0)) {
        if (!state->status) { state->status = 74; }
        print("shell: heredoc cleanup failed\n");
    }
}

/* Split before expanding so a variable's value cannot introduce operators.
 * Match the argument parser's quote and backslash handling. */
static bool split_commands(char *line, struct command_list *list)
{
    list->count = 0;
    while (*line == ' ' || *line == '\t') { ++line; }
    if (!*line || *line == '#') { return true; }
    char quote = 0, *start = line;
    bool word = false;
    enum list_operator op = LIST_ALWAYS;
    for (char *p = line;; ++p) {
        char c = *p;
        if (c == '\\') {
            if (!p[1]) { return false; }
            word = true;
            ++p;
            continue;
        }
        bool substitution = c == '$' && quote != '\'' && p[1] == '(';
        if (substitution || (!quote && c == '(')) {
            const char *end = group_end(p + (unsigned)substitution);
            if (!end) { return false; }
            p = line + (end - line);
            word = true;
            continue;
        }
        if (c == '\'' || c == '"') {
            if (!quote || quote == c) { quote = quote ? 0 : c; }
            word = true;
            continue;
        }
        bool pair = !quote && (c == '&' || c == '|') && p[1] == c;
        if (!c || (!quote && c == ';') || pair) {
            if (quote || !word || list->count == COMMAND_LIMIT) { return false; }
            list->entries[list->count].text = start;
            list->entries[list->count++].op = op;
            if (!c) { return true; }
            *p = 0;
            op = pair ? (c == '&' ? LIST_AND : LIST_OR) : LIST_ALWAYS;
            if (pair) { ++p; }
            start = p + 1;
            word = false;
        } else if (c != ' ' && c != '\t') {
            word = true;
        }
    }
}
static bool execute_line(struct shell_state *state, char *line);
static void source_file(struct shell_state *state, const char *path, bool stop_on_error)
{
    char text[SCRIPT_BYTES + 1];
    size_t bytes = 0;
    int64_t handle = uos_open(path, UOS_READ), got = 0;
    if (handle < 0) {
        state->status = 1;
        print("shell: cannot open script\n");
        return;
    }
    while (bytes < sizeof(text)) {
        size_t left = sizeof(text) - bytes;
        got = uos_read((uint64_t)handle, text + bytes, left < 512 ? left : 512);
        if (got <= 0) { break; }
        bytes += (size_t)got;
    }
    if (uos_close((uint64_t)handle) || got < 0) {
        state->status = 1;
        print("shell: cannot read script\n");
        return;
    }
    char *lines[SCRIPT_LINES];
    unsigned count = 0;
    if (bytes > SCRIPT_BYTES) { goto invalid; }
    for (size_t start = 0; start < bytes;) {
        size_t end = start;
        while (end < bytes && text[end] != '\n') { ++end; }
        size_t last = end;
        if (end < bytes && last > start && text[last - 1] == '\r') { --last; }
        if (last - start >= SHELL_LINE_BYTES || count == SCRIPT_LINES) { goto invalid; }
        for (size_t i = start; i < last; ++i) {
            unsigned char c = (unsigned char)text[i];
            if (c != '\t' && (c < 32 || c > 126)) { goto invalid; }
        }
        text[last] = 0;
        lines[count++] = text + start;
        start = end + 1;
    }
    state->sourcing = true;
    state->script = lines;
    state->script_count = count;
    state->script_next = 0;
    while (state->script_next < count && !state->exiting) {
        unsigned i = state->script_next++;
        bool valid = execute_line(state, lines[i]);
        if (stop_on_error && state->status) {
            print("source: stopped at line ");
            number(i + 1);
            print(" status=");
            number(state->status);
            print("\n");
            break;
        }
        if (!valid) { break; }
    }
    state->sourcing = false;
    state->script = 0;
    return;
invalid:
    state->status = 2;
    print("shell: invalid script text or size limits\n");
}
static bool execute_line(struct shell_state *state, char *line)
{
    struct command_list commands;
    if (!split_commands(line, &commands)) {
        state->status = 2;
        if (!monitor_hint(line)) { print("shell: invalid quoting, expansion or argument bounds\n"); }
        return false;
    }
    struct stream_command stream;
    bool streams[COMMAND_LIMIT];
    for (unsigned i = 0; i < commands.count; ++i) {
        enum stream_syntax syntax = parse_stream(commands.entries[i].text, &stream);
        if (syntax == STREAM_INVALID) {
            state->status = 2;
            print("shell: invalid pipe or redirection syntax\n");
            return false;
        }
        streams[i] = syntax == STREAM_VALID;
    }
    for (unsigned step = 0; step < commands.count && !state->exiting; ++step) {
        enum list_operator op = commands.entries[step].op;
        bool skip = (op == LIST_AND && state->status) || (op == LIST_OR && !state->status);
        if (streams[step]) {
            (void)parse_stream(commands.entries[step].text, &stream);
            if (!skip) {
                execute_stream(state, &stream);
            } else if (stream.heredoc && !read_heredoc(state, stream.input, 0)) {
                state->status = 2;
                print("shell: missing heredoc delimiter\n");
                return false;
            }
            continue;
        }
        if (skip) { continue; }
        const char *text = commands.entries[step].text;
        while (*text == ' ' || *text == '\t') { ++text; }
        if (*text == '(') {
            const char *end = group_end(text);
            const char *suffix = end ? end + 1 : text;
            while (*suffix == ' ' || *suffix == '\t') { ++suffix; }
            if (*suffix) {
                state->status = 2;
                print("shell: invalid subshell syntax\n");
                return false;
            }
            int64_t code = launch_group(text + 1, end, 0);
            state->status = code < 0 ? 127 : (uint64_t)code;
            continue;
        }
        struct app_args args;
        if (!expand_words(state, text, &args, true)) {
            state->status = 2;
            print("shell: invalid quoting, expansion or argument bounds\n");
            return false;
        }
        const char *p = args.count > 1 ? args.bytes + args.offset[1] : ".";
        unsigned kind = command_kind(args.bytes);
        int result = 0;
        if (!(kind == CMD_STATUS)) { state->status = 0; }
        if (kind == CMD_EXIT && args.count == 1) {
            state->exiting = true;
            return true;
        }
        if ((kind == CMD_HELP) && args.count == 1) {
            print(
                "pwd cd ls stat cat echo write mkdir rm rmdir cp mv replace reflink snapshot sync status path exit\n"
                "run [-i|-t SECONDS] PROGRAM\nexec PROGRAM\n"
                "runio IN OUT PROGRAM | pipe PROGRAM -- PROGRAM\n"
                "pipeio | bg SECONDS PROGRAM [args] | bgio\n"
                "jobs fg [PID] bg [PID] stop waitall stopall | Ctrl+Z suspends\n"
                "checkpoint PID FILE saves a stopped job | restore FILE runs it again\n"
                "env getenv setenv unsetenv export NAME=VALUE | profile save|load\n"
                "alias NAME=WORDS | unalias NAME | * ? | $(COMMAND) | ( COMMAND )\n");
            print(
                "source [-e] PATH | ; && ||\n"
                "sha256 PATH [hex]\n$NAME ${NAME} $?\n"
                "< IN <<EOF > OUT >> OUT | PROGRAM\n"
                "history [-c] | !! | !N | Up/Down | Tab completes paths\n"
                "sched | vmstat | policy [PID] | runlim MASK PROGRAM\n");
        } else if ((kind == CMD_STATUS) && args.count == 1) {
            number(state->status);
            print("\n");
        } else if (kind == CMD_HISTORY) {
            history_command(state, &args);
        } else if (kind == CMD_SCHED) {
            state->status = scheduling_command(&args);
        } else if (kind == CMD_VMSTAT) {
            state->status = vmstat_command(&args);
        } else if (kind == CMD_POLICY) {
            state->status = policy_command(&args);
        } else if (kind == CMD_RUNLIM) {
            run_limited(&args, &state->status);
        } else if (kind == CMD_EXPORT || kind == CMD_ALIAS || kind == CMD_UNALIAS) {
            state->status = bindings(state, &args, kind);
            if (state->status) { print("shell: invalid or unavailable binding\n"); }
        } else if (kind == CMD_SOURCE) {
            bool stop_on_error = args.count == 3 && same(p, "-e");
            if (state->sourcing) {
                state->status = 2;
                print("shell: nested source refused\n");
            } else if (args.count == 2 || stop_on_error) {
                source_file(state, stop_on_error ? args.bytes + args.offset[2] : p, stop_on_error);
            } else {
                state->status = 2;
                print("Usage: source [-e] PATH\n");
            }
        } else if (((kind == CMD_JOBS || kind == CMD_WAITALL || kind == CMD_STOPALL) && args.count == 1) ||
                   ((kind == CMD_FG || kind == CMD_STOP || kind == CMD_BG) && args.count <= 2)) {
            job_command(kind, state->jobs, args.count == 2 ? p : 0, &state->status);
        } else if (((kind == CMD_PATH) && args.count == 1) || ((kind == CMD_GETENV) && args.count == 2) ||
                   ((kind == CMD_ENV) && args.count == 1)) {
            result = environment((kind == CMD_ENV) ? 0 : (kind == CMD_PATH) ? "PATH" : p);
            state->status = result ? 1 : 0;
        } else if (((kind == CMD_SETENV) && args.count == 3) || ((kind == CMD_UNSETENV) && args.count == 2)) {
            int64_t r = (kind == CMD_SETENV) ? uos_setenv(p, args.bytes + args.offset[2]) : uos_unsetenv(p);
            result = r != 0;
            state->status = result ? 1 : 0;
            if (r == UOS_ENOSPC) { print("shell: environment is full (8 variables)\n"); }
        } else if ((kind == CMD_PROFILE) && (args.count == 2 || args.count == 3) &&
                   (same(p, "save") || same(p, "load"))) {
            const char *path = args.count == 3 ? args.bytes + args.offset[2] : "/data/session.env";
            bool save = same(p, "save");
            int64_t r = uos_profile(save ? UOS_PROFILE_SAVE : UOS_PROFILE_LOAD, path);
            state->status = r ? 1 : 0;
            if (r) {
                print("shell: profile refused; environment retained\n");
            } else {
                print(save ? "Profile saved: " : "Profile loaded: ");
                print(path);
                print("\n");
            }
        } else if ((kind == CMD_EXEC) && args.count >= 2) {
            if (job_count(state->jobs)) {
                state->status = 1;
                print("shell: use fg or stop first\n");
                continue;
            }
            struct app_args next;
            words(&next, &args, 1, args.count);
            int64_t r = program(&next);
            if (!r) { r = uos_exec(&next); }
            state->status = 127;
            print(r == UOS_ENOENT ? "shell: program not found\n" : "shell: exec failed; current shell retained\n");
        } else if (((kind == CMD_RUN) && args.count >= 2) || ((kind == CMD_RUNIO) && args.count >= 4) ||
                   ((kind == CMD_PIPE) && args.count >= 4) || ((kind == CMD_PIPEIO) && args.count >= 6) ||
                   ((kind == CMD_BG) && args.count >= 3) || ((kind == CMD_BGIO) && args.count >= 5)) {
            struct app_args child, right;
            struct uos_stdio io = {0};
            bool piping = (kind == CMD_PIPE) || (kind == CMD_PIPEIO),
                 background = (kind == CMD_BG) || (kind == CMD_BGIO);
            unsigned slot = job_slot(state->jobs, 0);
            if ((piping && job_count(state->jobs)) || slot == JOB_LIMIT) {
                state->status = 1;
                print("shell: use fg or stop first\n");
                continue;
            }
            bool redirected = (kind == CMD_RUNIO) || (kind == CMD_PIPEIO) || (kind == CMD_BGIO);
            unsigned first = (redirected ? 3u : 1u) + (background ? 1u : 0u), seconds = redirected ? 30 : 10;
            unsigned launch_flags = 0;
            if (kind == CMD_RUN && same(p, "-i")) {
                if (args.count < 3) {
                    state->status = 2;
                    print("run -i PROGRAM\n");
                    continue;
                }
                first = 2;
                launch_flags = UOS_SPAWN_TERMINAL_IDLE;
            } else if (kind == CMD_RUN && same(p, "-t")) {
                if (args.count < 4 || !(seconds = timeout(args.bytes + args.offset[2]))) {
                    state->status = 2;
                    print("run -t SECONDS PROGRAM (1..300s)\n");
                    continue;
                }
                first = 3;
            }
            if (background && (!(seconds = timeout(p)) || (redirected && seconds > 30))) {
                state->status = 2;
                print(redirected ? "bgio: timeout must be 1..30s\n" : "bg: timeout must be 1..300s\n");
                continue;
            }
            if (redirected) {
                for (unsigned i = 0; i < 2; ++i) {
                    const char *path = args.bytes + args.offset[i + 1 + (background ? 1u : 0u)];
                    char *target = i ? io.output : io.input;
                    if (!same(path, "-")) {
                        do {
                            *target++ = *path;
                        } while (*path++);
                    }
                }
            }
            unsigned split = args.count;
            if (piping) {
                unsigned separators = 0;
                for (unsigned i = first; i < args.count; ++i) {
                    if (same(args.bytes + args.offset[i], "--")) {
                        split = i;
                        ++separators;
                    }
                }
                if (separators != 1 || split == first || split + 1 == args.count) {
                    state->status = 2;
                    print("shell: use pipe <ELF> [args] -- <ELF> [args]\n");
                    continue;
                }
            }
            words(&child, &args, first, split);
            int64_t code;
            if (program(&child)) {
                state->status = 127;
                print("shell: program not found: ");
                print(child.bytes);
                print("\n");
                continue;
            }
            if (piping) {
                words(&right, &args, split + 1, args.count);
                if (program(&right)) {
                    state->status = 127;
                    print("shell: program not found\n");
                    continue;
                }
                code = pipeline_result(uos_pipeline(&child, &right, seconds, redirected ? &io : 0), state->jobs);
            } else {
                if (kind == CMD_RUN && first == 1) { launch_flags = terminal_tool(child.bytes); }
                if (command_mode()) { launch_flags = UOS_SPAWN_INHERIT_STREAMS; }
                int64_t pid = uos_spawn_ex(&child, seconds, redirected ? &io : 0, launch_flags | job_flags(background));
                if (background && pid >= 0) {
                    state->jobs[slot] = (uint64_t)pid;
                    print("job pid=");
                    number((uint64_t)pid);
                    print("\n");
                    continue;
                }
                code = foreground_wait(pid, state->jobs);
                terminal_back();
            }
            job_result(code, piping, &state->status);
        } else if ((kind == CMD_CP) && args.count == 3) {
            result = uos_copy(p, args.bytes + args.offset[2]) < 0;
        } else if (kind == CMD_REFLINK && args.count == 3) {
            result = uos_reflink(p, args.bytes + args.offset[2]) < 0;
        } else if (kind == CMD_SNAPSHOT && args.count == 3) {
            result = uos_snapshot(p, args.bytes + args.offset[2]) < 0;
        } else if (kind == CMD_CHECKPOINT && args.count == 3) {
            checkpoint_job(state, p, args.bytes + args.offset[2]);
        } else if (kind == CMD_RESTORE && args.count == 2) {
            struct app_args saved;
            words(&saved, &args, 1, 2);
            int64_t pid = uos_spawn_ex(&saved, UOS_SPAWN_TIMEOUT_MAX, 0, UOS_SPAWN_RESTORE | job_flags(false));
            if (pid < 0) {
                state->status = 1;
                print(
                    pid == UOS_ENOENT       ? "restore: no such checkpoint, or a file it had open is gone\n"
                        : pid == UOS_EACCES ? "restore: the program changed since the checkpoint\n"
                        : pid == UOS_EIO    ? "restore: the checkpoint is damaged or does not fit this program\n"
                                            : "restore: failed\n");
            } else {
                int64_t code = foreground_wait(pid, state->jobs);
                terminal_back();
                job_result(code, 0, &state->status);
            }
        } else if (((kind == CMD_MV) || (kind == CMD_REPLACE)) && args.count == 3) {
            int64_t r = (kind == CMD_REPLACE) ? uos_publish(p, args.bytes + args.offset[2])
                                              : uos_rename(p, args.bytes + args.offset[2]);
            state->status = r ? 1 : 0;
            if (r) {
                print(
                    r == UOS_EEXIST       ? "shell: target exists; mv does not overwrite\n"
                        : r == UOS_EBUSY  ? "shell: file is open; close handles first\n"
                        : r == UOS_EXDEV  ? "shell: operation requires the same filesystem\n"
                        : r == UOS_EROFS  ? "shell: read-only filesystem\n"
                        : r == UOS_EISDIR ? "shell: operation accepts regular files only\n"
                        : r == UOS_ENOENT ? "shell: source or parent not found\n"
                                          : "shell: rename failed\n");
            }
        } else if ((kind == CMD_STAT) && args.count == 2) {
            struct uos_entry e;
            result = uos_stat(p, &e) != 0;
            if (!result) {
                print(e.type == UOS_FILE ? "type=file bytes=" : "type=directory bytes=");
                number(e.bytes);
                print(" path=");
                print(p);
                print("\n");
            }
        } else if ((kind == CMD_SYNC) && args.count == 1) {
            result = uos_sync() != 0;
        } else if ((kind == CMD_SHA256) && (args.count == 2 || args.count == 3)) {
            unsigned char digest[32];
            char hex[65];
            const char *digits = "0123456789abcdef";
            const char *expected = args.count == 3 ? args.bytes + args.offset[2] : NULL;
            if (expected) {
                bool valid = uos_length(expected) == 64;
                for (unsigned i = 0; valid && i < 64; ++i) {
                    char c = expected[i];
                    valid = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                }
                if (!valid) {
                    state->status = 2;
                    print("sha256: expected 64 hex digits\n");
                    continue;
                }
            }
            int64_t r = uos_filehash(p, digest);
            result = r != 0;
            if (r == UOS_ENOENT) {
                state->status = 1;
                print("shell: file not found: ");
                print(p);
                print("\n");
                continue;
            }
            if (!result) {
                for (unsigned i = 0; i < 32; ++i) {
                    hex[i * 2] = digits[digest[i] >> 4];
                    hex[i * 2 + 1] = digits[digest[i] & 15];
                }
                hex[64] = 0;
                print(hex);
                print("  ");
                print(p);
                print("\n");
                if (expected) {
                    for (unsigned i = 0; i < 64; ++i) {
                        char c = expected[i];
                        if (c >= 'A' && c <= 'F') { c += 'a' - 'A'; }
                        if (c != hex[i]) {
                            state->status = 1;
                            print("sha256: mismatch\n");
                            break;
                        }
                    }
                }
            }
        } else if (kind == CMD_PWD && args.count == 1) {
            char cwd[256];
            result = uos_getcwd(cwd, sizeof(cwd)) < 0;
            if (!result) {
                print(cwd);
                print("\n");
            }
        } else if ((kind == CMD_CD) && args.count <= 2) {
            char home[APP_ENV_VALUE_BYTES];
            if (args.count == 1) {
                if (uos_getenv("HOME", home, sizeof(home)) < 0) {
                    result = 1;
                } else {
                    result = uos_chdir(home) != 0;
                }
            } else {
                result = uos_chdir(p) != 0;
            }
        } else if ((kind == CMD_LS) && args.count <= 2) {
            result = list(p);
        } else if ((kind == CMD_CAT) && args.count == 2) {
            result = cat(p);
        } else if (kind == CMD_ECHO) {
            for (unsigned i = 1; i < args.count; ++i) {
                if (i > 1) { print(" "); }
                print(args.bytes + args.offset[i]);
            }
            print("\n");
        } else if ((kind == CMD_WRITE) && args.count == 3) {
            const char *data = args.bytes + args.offset[2];
            size_t bytes = uos_length(data);
            result = uos_replace(p, data, bytes) != (int64_t)bytes;
        } else if ((kind == CMD_MKDIR) && args.count == 2) {
            result = uos_mkdir(p) != 0;
        } else if (((kind == CMD_RM) || (kind == CMD_RMDIR)) && args.count == 2) {
            result = uos_remove(p, (kind == CMD_RMDIR)) != 0;
        } else if (kind != CMD_OTHER) {
            state->status = 2;
            print("Invalid arguments: ");
            print(args.bytes);
            print("\n");
        } else if (monitor_hint(args.bytes)) {
            state->status = 2;
        } else {
            if (job_count(state->jobs) == JOB_LIMIT) {
                state->status = 1;
                print("shell: use fg or stop first\n");
                continue;
            }
            if (program(&args)) {
                state->status = 127;
                print("shell: unknown command or arguments; type help\n");
                continue;
            }
            unsigned flags = command_mode() ? UOS_SPAWN_INHERIT_STREAMS : terminal_tool(args.bytes);
            int64_t pid = uos_spawn_ex(&args, 10, 0, flags | job_flags(false));
            int64_t code = foreground_wait(pid, state->jobs);
            terminal_back();
            job_result(code, 0, &state->status);
        }
        if (result) {
            state->status = 1;
            print("shell: operation failed\n");
        }
    }
    return true;
}

static void submit_line(struct shell_state *state, char *line)
{
    const char *record = line, *entry;
    while (*record == ' ' || *record == '\t') { ++record; }
    if (!*record || *record == '#') { return; }
    char work[SHELL_LINE_BYTES];
    if (history_recall(&state->history, record, &entry)) {
        if (!entry) {
            state->status = 1;
            print("shell: history entry unavailable\n");
            return;
        }
        /* Copy the entry before running it because replay can clear history. */
        copy_line(line, entry);
        record = line;
        print("Replay: ");
        print(line);
        print("\n");
    }
    copy_line(work, record);
    state->history_used = false;
    if (execute_line(state, work) && !state->history_used && !state->exiting) { history_add(&state->history, record); }
}
int app_main(void)
{
    char line[SHELL_LINE_BYTES], cwd[256];
    struct shell_state state = {0};
    if (uos_argc() > 1) {
        char option[16];
        if (uos_arg(1, option, sizeof(option)) < 0) { return 2; }
        if (uos_argc() == 3 && same(option, "-c")) {
            if (uos_arg(2, line, sizeof(line)) < 0) { return 2; }
            (void)execute_line(&state, line);
            return (int)state.status;
        }
        if (uos_argc() == 2 && same(option, "--stream")) {
            unsigned used = 0;
            bool overlong = false, cr = false;
            print("OurOS EL0 shell. Type help; exit closes this terminal.\r\n$ ");
            while (!state.exiting) {
                char key;
                int64_t n = uos_nfd_read(0, &key, 1);
                if (n == UOS_EAGAIN) {
                    struct uos_poll_fd input = {.fd = 0, .events = UOS_EVENT_READ};
                    int64_t ready = uos_poll(&input, 1, 1000);
                    if (ready >= 0 || (ready == UOS_EINTR && uos_signal_wait(0) == UOS_SIGWINCH)) { continue; }
                }
                if (n <= 0) {
                    if (!n && used && !overlong) {
                        line[used] = 0;
                        (void)execute_line(&state, line);
                    }
                    break;
                }
                if (key == '\n' && cr) {
                    cr = false;
                    continue;
                }
                cr = key == '\r';
                if (key == '\r' || key == '\n') {
                    print("\r\n");
                    if (overlong) {
                        print("shell: line too long\r\n");
                        state.status = 2;
                    } else if (used) {
                        line[used] = 0;
                        (void)execute_line(&state, line);
                    }
                    used = 0;
                    overlong = false;
                    if (!state.exiting) { print("$ "); }
                } else if (key == 3) {
                    used = 0;
                    overlong = false;
                    print("^C\r\n$ ");
                } else if (key == 4 && !used) {
                    break;
                } else if ((key == 8 || key == 127) && used && !overlong) {
                    --used;
                    print("\b \b");
                } else if (key >= ' ' && key < 127 && !overlong) {
                    if (used + 1 == sizeof(line)) {
                        overlong = true;
                    } else {
                        line[used++] = key;
                        (void)uos_write(&key, 1);
                    }
                }
            }
            return (int)state.status;
        }
        if (uos_argc() != 2 || !same(option, "--noprofile")) {
            print("Usage: SHELL.ELF [--noprofile | -c COMMAND]\n");
            return 2;
        }
    } else {
        struct uos_entry entry;
        if (!uos_stat("/data/session.env", &entry)) {
            if (uos_profile(UOS_PROFILE_LOAD, "/data/session.env")) {
                print("shell: profile refused; environment retained\n");
            } else {
                print("shell: profile loaded /data/session.env\n");
            }
        }
    }
#if defined(__riscv) && __riscv_xlen == 64
    print("OurOS EL0 shell. Type help; exit powers off the RV64 guest.\n");
#elif defined(__x86_64__)
    print("OurOS EL0 shell. Type help; exit powers off the x86_64 guest.\n");
#else
    print("OurOS EL0 shell. Type help; exit returns to monitor.\n");
#endif
    /* Task 574: take the terminal for this shell's group; job control is on
     * when that works, which needs a controlling terminal. */
    job_control = !uos_tcsetpgrp((uint64_t)uos_getpgid(0));
    /* Leave the fixed user stack available for nested source/launch frames. */
    int64_t page = uos_alloc_pages(1);
    if (page > 0) { state.history.lines = (void *)(uintptr_t)page; }
    int result = 0;
    while (!state.exiting) {
        if (uos_getcwd(cwd, sizeof(cwd)) < 0) {
            result = 1;
            break;
        }
        print("user:");
        print(cwd);
        print("$ ");
        struct uos_line_options options = {
            .history = (uintptr_t)state.history.lines,
            .commands = (uintptr_t)command_names,
            .count = state.history.count,
            .next = (unsigned)(state.history.last % HISTORY_LIMIT),
            .command_bytes = sizeof(command_names)};
        int64_t n = uos_readline_edit(line, sizeof(line), &options);
        if (n == UOS_EOF) { break; }
        if (n < 0) {
            state.status = 2;
            print("shell: input rejected; command not executed\n");
            if (n == UOS_ERROR) { continue; }
            result = 1;
            break;
        }
        if (n) { submit_line(&state, line); }
    }
    if (state.history.lines && uos_free_pages(state.history.lines)) { return 1; }
    return result;
}
