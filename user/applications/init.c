/* INIT: a user-space init (kernel plan task 553).
 *
 *   INIT.ELF [CONFIG]          default /boot/INIT.CFG
 *
 * CONFIG holds entries separated by newlines or ';':
 *   respawn NAME /boot/PROGRAM [ARGS]   restarted when it exits, at most
 *                                       INIT_RESTARTS times
 *   once NAME /boot/PROGRAM [ARGS]      started once and reaped
 *   shutdown SECONDS                    clean shutdown after SECONDS
 * Child exits are watched through one event set (task 550). At shutdown
 * init sends SIGTERM to every running child, reaps them and exits 0. */
#include "user.h"
#include "libc.h"

enum { INIT_JOBS = UOS_JOB_MAX, INIT_RESTARTS = 3, INIT_CONFIG_BYTES = 1024 };

struct job {
    char name[16];
    struct app_args args;
    bool respawn;
    unsigned restarts;
    int64_t pid;
};

static struct job jobs[INIT_JOBS];
static unsigned job_count;
static uint64_t shutdown_ms;

static const char *skip(const char *p)
{
    while (*p == ' ' || *p == '\t') { ++p; }
    return p;
}

static bool word(const char **p, char *out, size_t capacity)
{
    *p = skip(*p);
    size_t n = 0;
    while (**p && **p != ' ' && **p != '\t') {
        if (n + 1 == capacity) { return false; }
        out[n++] = *(*p)++;
    }
    out[n] = 0;
    return n > 0;
}

static bool parse_entry(const char *line)
{
    char kind[12];
    line = skip(line);
    if (!*line || *line == '#') { return true; }
    if (!word(&line, kind, sizeof(kind))) { return false; }
    if (!strcmp(kind, "shutdown")) {
        char seconds[8];
        if (!word(&line, seconds, sizeof(seconds))) { return false; }
        unsigned value = 0;
        for (const char *s = seconds; *s; ++s) {
            if (*s < '0' || *s > '9' || value > 3600) { return false; }
            value = value * 10 + (unsigned)(*s - '0');
        }
        shutdown_ms = (uint64_t)value * 1000;
        return value > 0 && !*skip(line);
    }
    if (job_count == INIT_JOBS || (strcmp(kind, "respawn") && strcmp(kind, "once"))) { return false; }
    struct job *job = &jobs[job_count];
    if (!word(&line, job->name, sizeof(job->name))) { return false; }
    line = skip(line);
    if (strncmp(line, "/boot/", 6) || !app_args_parse(line, &job->args)) { return false; }
    job->respawn = !strcmp(kind, "respawn");
    ++job_count;
    return true;
}

static bool load(const char *path)
{
    static char text[INIT_CONFIG_BYTES + 1];
    int64_t fd = uos_nfd_open(path, UOS_READ);
    if (fd < 0) {
        printf("init: cannot open %s (%lld)\n", path, (long long)fd);
        return false;
    }
    /* A numbered read moves at most one pipe buffer, so read in chunks. */
    int64_t bytes = 0, got;
    while (bytes < INIT_CONFIG_BYTES && (got = uos_nfd_read((unsigned)fd, text + bytes, 256)) > 0) { bytes += got; }
    (void)uos_nfd_close((unsigned)fd);
    if (bytes <= 0 || bytes >= INIT_CONFIG_BYTES) {
        printf("init: read of %s returned %lld\n", path, (long long)bytes);
        return false;
    }
    text[bytes] = 0;
    char *line = text;
    for (char *p = text;; ++p) {
        if (*p == '\n' || *p == ';' || *p == '\r' || !*p) {
            bool last = !*p;
            *p = 0;
            if (!parse_entry(line)) {
                printf("init: invalid entry '%s'\n", line);
                return false;
            }
            if (last) { break; }
            line = p + 1;
        }
    }
    return job_count > 0;
}

static int64_t event_set(unsigned op, uint64_t id, uint64_t address, uint64_t capacity, uint64_t ms)
{ return uos_call(UOS_SYS_EVENT_WAIT, op, id, address, UOS_EVENT_SET, capacity, ms); }

static bool watch(int64_t set, uint32_t op, uint64_t cookie, int64_t pid)
{
    struct uos_event_set_ctl ctl = {
        op, UOS_ESET_ONESHOT, cookie, {.object = (uint64_t)pid, .source = UOS_EVENT_CHILD, .events = UOS_EVENT_READ}};
    return !event_set(UOS_ESET_CTL, (uint64_t)set, (uintptr_t)&ctl, 0, 0);
}

static bool start(int64_t set, struct job *job)
{
    job->pid = uos_spawn_ex(&job->args, UOS_SPAWN_TIMEOUT_MAX, 0, 0);
    if (job->pid <= 0) {
        printf("init: %s failed to start (%lld)\n", job->name, (long long)job->pid);
        job->pid = 0;
        return false;
    }
    printf("init: started %s pid=%lld\n", job->name, (long long)job->pid);
    if (watch(set, UOS_ESET_ADD, (uint64_t)(job - jobs), job->pid)) { return true; }
    (void)uos_signal_send((uint64_t)job->pid, UOS_SIGTERM);
    (void)uos_wait((uint64_t)job->pid);
    job->pid = 0;
    return false;
}

static bool configured(uint64_t pid)
{
    for (unsigned i = 0; i < job_count; ++i) {
        if ((uint64_t)jobs[i].pid == pid) { return true; }
    }
    return false;
}

/* PID 1 can acquire children that were never in the configuration. The
 * paged inventory keeps this scan bounded even with enlarged proclimits. */
static bool reap_adopted(bool stop, unsigned *remaining)
{
    static struct uos_process_page page;
    uint64_t cursor = 0;
    *remaining = 0;
    do {
        if (uos_processes_page(&page, cursor) || page.count > UOS_PROCESS_PAGE_MAX) { return false; }
        for (unsigned i = 0; i < page.count; ++i) {
            const struct uos_process_entry *entry = &page.entries[i].process;
            if (!(entry->flags & UOS_PROCESS_CHILD) || (entry->flags & UOS_PROCESS_THREAD) ||
                entry->parent_pid != page.caller_pid || configured(entry->pid)) {
                continue;
            }
            struct uos_child_info info;
            if (uos_child_poll(entry->pid, &info)) { return false; }
            if (!info.finished && !stop) {
                ++*remaining;
                continue;
            }
            if (!info.finished && uos_signal_send(entry->pid, UOS_SIGTERM)) { return false; }
            int64_t code = uos_wait(entry->pid);
            if (code < 0) { return false; }
            printf("init: adopted child pid=%llu reaped code=%lld\n", (unsigned long long)entry->pid, (long long)code);
            if (stop) { ++*remaining; } /* Rescan for descendants adopted during shutdown. */
        }
        cursor = page.next_cursor;
    } while (cursor);
    return true;
}

int app_main(void)
{
    char config[96] = "/boot/INIT.CFG";
    if (uos_argc() > 2 || (uos_argc() == 2 && uos_arg(1, config, sizeof(config)) <= 0) || !load(config)) {
        printf("init: no valid configuration at %s\n", config);
        return 2;
    }
    int64_t set = event_set(UOS_ESET_CREATE, 0, 0, 0, 0);
    if (set <= 0) { return 3; }
    bool system_init = uos_getpid() == 1;
    if (system_init) { uos_puts("init: running as PID 1\n"); }
    for (unsigned i = 0; i < job_count; ++i) { (void)start(set, &jobs[i]); }
    int64_t deadline = shutdown_ms ? uos_time_us() + (int64_t)shutdown_ms * 1000 : 0;
    unsigned running = 0;
    for (unsigned i = 0; i < job_count; ++i) { running += jobs[i].pid != 0; }
    unsigned adopted = 0;
    while (!deadline || uos_time_us() < deadline) {
        if (system_init && !reap_adopted(false, &adopted)) { return 4; }
        if (!running && !adopted && !deadline) { break; }
        if (!running) {
            (void)uos_sleep_ms(50);
            continue;
        }
        struct uos_event_ready ready[INIT_JOBS];
        int64_t n = event_set(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)ready, INIT_JOBS, 200);
        for (int64_t i = 0; i < n; ++i) {
            struct job *job = &jobs[ready[i].cookie];
            int64_t code = uos_wait((uint64_t)job->pid);
            printf("init: %s exited code=%lld\n", job->name, (long long)code);
            (void)watch(set, UOS_ESET_DEL, 0, job->pid);
            job->pid = 0;
            --running;
            if (job->respawn && job->restarts < INIT_RESTARTS) {
                ++job->restarts;
                printf("init: restarting %s (%u of %u)\n", job->name, job->restarts, INIT_RESTARTS);
                running += start(set, job);
            } else if (job->respawn) {
                printf("init: %s stopped after %u restarts\n", job->name, job->restarts);
            }
        }
    }
    unsigned stopped = 0;
    for (unsigned i = 0; i < job_count; ++i) {
        if (!jobs[i].pid) { continue; }
        (void)uos_signal_send((uint64_t)jobs[i].pid, UOS_SIGTERM);
        printf("init: %s stopped with SIGTERM code=%lld\n", jobs[i].name, (long long)uos_wait((uint64_t)jobs[i].pid));
        jobs[i].pid = 0;
        ++stopped;
    }
    if (system_init) {
        do {
            if (!reap_adopted(true, &adopted)) { return 4; }
        } while (adopted);
    }
    (void)event_set(UOS_ESET_CLOSE, (uint64_t)set, 0, 0, 0);
    printf("init: clean shutdown, %u still running were stopped\n", stopped);
    return 0;
}
