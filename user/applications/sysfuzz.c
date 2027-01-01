/* Coverage-guided syscall fuzzer (task 615).
 *
 * An input is up to CALLS system calls with six arguments each. Calls come
 * from the ABI's numbered syscall IDs (0 to UOS_SYS_LAST, generated into
 * user_abi.h from docs/syscall-abi-v1.1.tsv) minus a short list that would
 * end the fuzzer, take the console or start programs. Each argument has a
 * kind: a constant, a pointer into a scratch page, a known bad pointer, a
 * path, a path's length, or the result of an earlier call in the input, so
 * handles flow from one call to the next. Inputs print as text:
 *
 *     ID:ARG,ARG,ARG,ARG,ARG,ARG/ID:...   ARG = c|b|x|r|p|l followed by hex
 *
 * Every input runs in a forked child that drops to uid and gid 4242 (when
 * the fuzzer runs as root) and unveils only /tmp/fz, /boot, /proc and /dev.
 * The parent prints the input before running it, so a kernel crash leaves
 * the input that caused it on the console, and keeps it when /proc/kcov's
 * block count grew during the run (a -KernelCoverage kernel, task 618).
 * Without coverage it still generates and runs inputs, unguided.
 *
 *     sysfuzz run SECONDS [SEED]   fuzz, then print the corpus
 *     sysfuzz replay INPUT         run one input and print each call's result
 *     sysfuzz replay -             read inputs from the console, one call per
 *                                  line, `go` after each input, `end` to stop
 */
#include "user.h"
#include "libc.h"

enum { CALLS = 6, ARGS = 6, CORPUS = 160, SCRATCH = 4096, TEXT = 512, TIMEOUT_MS = 400 };
enum input_result { INPUT_EXITED, INPUT_TIMED_OUT, INPUT_UNREAPED };
enum { K_CONST, K_BUF, K_BAD, K_RESULT, K_PATH, K_LENGTH, KINDS };
static const char kind_letters[] = "cbxrpl";
struct arg {
    uint8_t kind;
    uint64_t value;
};
struct call {
    uint16_t id;
    struct arg arg[ARGS];
};
struct input {
    unsigned count;
    struct call call[CALLS];
};

/* Not fuzzed: they end the child early, take the console, sleep, or start
 * other programs (whose output and children would outlive the input). */
static const uint16_t denied[] = {UOS_SYS_EXIT,     UOS_SYS_WRITE,         UOS_SYS_SLEEP_MS,    UOS_SYS_READLINE,
                                  UOS_SYS_SPAWN,    UOS_SYS_SPAWN_IO,      UOS_SYS_STDIN,       UOS_SYS_PIPE_RUN,
                                  UOS_SYS_EXEC,     UOS_SYS_SPAWN_APPEND,  UOS_SYS_PIPE_APPEND, UOS_SYS_PIPE_CHAIN,
                                  UOS_SYS_SPAWN_EX, UOS_SYS_SPAWN_LIMITED, UOS_SYS_SLEEP_US,    UOS_SYS_READLINE_EDIT,
                                  UOS_SYS_READKEY,  UOS_SYS_TERMINAL,      UOS_SYS_FORK,        UOS_SYS_CLONE,
                                  UOS_SYS_EXECVE};
static const char *const paths[] = {"/tmp/fz/a",    "/tmp/fz/b",     "/tmp/fz/d", "/tmp/fz", "/boot/HELLO.ELF",
                                    "/proc/vmstat", "/dev/null",     "/",         "",        "/tmp/fz/d/../a",
                                    "/data",        "/proc/1/status"};
enum { PATHS = sizeof(paths) / sizeof(*paths) };
static const uint64_t constants[] = {0,          1,
                                     2,          3,
                                     7,          8,
                                     16,         31,
                                     64,         255,
                                     256,        4096,
                                     65536,      0x7fffffff,
                                     0xffffffff, UINT64_C(0x8000000000000000),
                                     UINT64_MAX, UINT64_MAX - 1};
enum { CONSTANTS = sizeof(constants) / sizeof(*constants), BAD = 6 };

static uint16_t allowed[UOS_SYS_LAST + 1];
static unsigned allowed_count;
static uint64_t rng;
static struct input corpus[CORPUS];
static unsigned corpus_count;
static unsigned char scratch[SCRATCH] __attribute__((aligned(4096)));

static uint64_t next_random(void)
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * UINT64_C(2685821657736338717);
}
static unsigned below(unsigned n) { return n ? (unsigned)(next_random() % n) : 0; }

static void build_allowed(void)
{
    for (unsigned id = 0; id <= UOS_SYS_LAST; ++id) {
        bool deny = false;
        for (unsigned i = 0; i < sizeof(denied) / sizeof(*denied); ++i) { deny |= denied[i] == id; }
        if (!deny) { allowed[allowed_count++] = (uint16_t)id; }
    }
}

static struct arg random_arg(unsigned position)
{
    unsigned roll = below(100);
    if (roll < 38) {
        uint64_t value = below(4) ? constants[below(CONSTANTS)] : next_random() >> below(64);
        return (struct arg){K_CONST, value};
    }
    if (roll < 54) { return (struct arg){K_BUF, below(SCRATCH)}; }
    if (roll < 63) { return (struct arg){K_BAD, below(BAD)}; }
    if (roll < 73 && position) { return (struct arg){K_RESULT, below(position)}; }
    if (roll < 88) { return (struct arg){K_PATH, below(PATHS)}; }
    return (struct arg){K_LENGTH, below(PATHS)};
}
static void random_call(struct call *c, unsigned position)
{
    c->id = allowed[below(allowed_count)];
    for (unsigned a = 0; a < ARGS; ++a) { c->arg[a] = random_arg(position); }
}
static void random_input(struct input *in)
{
    in->count = 1 + below(CALLS);
    for (unsigned i = 0; i < in->count; ++i) { random_call(&in->call[i], i); }
}
static void mutate(struct input *in)
{
    for (unsigned steps = 1 + below(3); steps; --steps) {
        unsigned at = below(in->count);
        switch (below(6)) {
            case 0: in->call[at].arg[below(ARGS)] = random_arg(at); break;
            case 1: in->call[at].id = allowed[below(allowed_count)]; break;
            case 2:
                if (in->count < CALLS) {
                    for (unsigned i = in->count; i > at; --i) { in->call[i] = in->call[i - 1]; }
                    random_call(&in->call[at], at);
                    ++in->count;
                }
                break;
            case 3:
                if (in->count > 1) {
                    for (unsigned i = at; i + 1 < in->count; ++i) { in->call[i] = in->call[i + 1]; }
                    --in->count;
                }
                break;
            case 4:
                if (corpus_count) { /* splice another input's tail */
                    const struct input *other = &corpus[below(corpus_count)];
                    unsigned from = below(other->count);
                    while (in->count < CALLS && from < other->count) { in->call[in->count++] = other->call[from++]; }
                }
                break;
            default: {
                struct arg *a = &in->call[at].arg[below(ARGS)];
                if (a->kind == K_CONST) {
                    unsigned how = below(3);
                    a->value = how == 0 ? a->value + 1
                        : how == 1      ? a->value - 1
                                        : a->value ^ (UINT64_C(1) << below(64));
                }
            } break;
        }
    }
}

static size_t format_input(const struct input *in, char *out, size_t capacity)
{
    size_t used = 0;
    for (unsigned i = 0; i < in->count && used < capacity; ++i) {
        used += (size_t)snprintf(out + used, capacity - used, "%s%u:", i ? "/" : "", in->call[i].id);
        for (unsigned a = 0; a < ARGS && used < capacity; ++a) {
            const struct arg *g = &in->call[i].arg[a];
            used += (size_t)snprintf(
                out + used, capacity - used, "%s%c%llx", a ? "," : "", kind_letters[g->kind],
                (unsigned long long)g->value);
        }
    }
    return used;
}
/* One call; returns the text after it, or NULL. */
static const char *parse_call(const char *p, struct call *c)
{
    char *end;
    unsigned long id = strtoul(p, &end, 10);
    if (end == p || *end != ':' || id > UOS_SYS_LAST) { return NULL; }
    c->id = (uint16_t)id;
    p = end + 1;
    for (unsigned a = 0; a < ARGS; ++a) {
        const char *letter = *p ? strchr(kind_letters, *p) : NULL;
        if (!letter) { return NULL; }
        c->arg[a].kind = (uint8_t)(letter - kind_letters);
        c->arg[a].value = strtoull(p + 1, &end, 16);
        if (end == p + 1) { return NULL; }
        p = end;
        if (a + 1 < ARGS) {
            if (*p != ',') { return NULL; }
            ++p;
        }
    }
    return p;
}
static bool parse_input(const char *text, struct input *in)
{
    *in = (struct input){0};
    const char *p = text;
    while (*p) {
        if (in->count == CALLS || !(p = parse_call(p, &in->call[in->count++]))) { return false; }
        if (*p == '/') {
            ++p;
        } else if (*p) {
            return false;
        }
    }
    return in->count > 0;
}

static uint64_t bad_pointer(uint64_t index)
{
    static const uint64_t bad[BAD] = {0, 1, 0, 0x40080000, UINT64_C(0xffff000000000000), UINT64_C(0x0000800000000000)};
    return index % BAD == 2 ? (uintptr_t)scratch + SCRATCH - 1 : bad[index % BAD];
}
static uint64_t resolve(const struct arg *a, const int64_t *results, unsigned position)
{
    switch (a->kind) {
        case K_BUF: return (uintptr_t)scratch + a->value % SCRATCH;
        case K_BAD: return bad_pointer(a->value);
        case K_RESULT: return a->value < position ? (uint64_t)results[a->value] : 0;
        case K_PATH: return (uintptr_t)paths[a->value % PATHS];
        case K_LENGTH: return strlen(paths[a->value % PATHS]);
        default: return a->value;
    }
}

/* Runs in the forked child; never returns. */
static void child(const struct input *in, bool report)
{
    struct uos_resid ids = {4242, 4242, 4242, 4242, 4242, 4242};
    (void)uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_SETRES, (uintptr_t)&ids);
    (void)uos_unveil("/tmp/fz", UOS_UNVEIL_READ | UOS_UNVEIL_WRITE | UOS_UNVEIL_CREATE);
    (void)uos_unveil("/boot", UOS_UNVEIL_READ);
    (void)uos_unveil("/proc", UOS_UNVEIL_READ);
    (void)uos_unveil("/dev", UOS_UNVEIL_READ | UOS_UNVEIL_WRITE);
    (void)uos_unveil_lock();
    for (unsigned i = 0; i < SCRATCH; ++i) { scratch[i] = (unsigned char)(i * 37 + (i >> 8)); }
    int64_t results[CALLS] = {0};
    for (unsigned i = 0; i < in->count; ++i) {
        uint64_t v[ARGS];
        for (unsigned a = 0; a < ARGS; ++a) { v[a] = resolve(&in->call[i].arg[a], results, i); }
        results[i] = uos_call(in->call[i].id, v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    if (report) {
        char line[160];
        size_t used = (size_t)snprintf(line, sizeof(line), "SYSFUZZ result");
        for (unsigned i = 0; i < in->count && used < sizeof(line); ++i) {
            used += (size_t)snprintf(line + used, sizeof(line) - used, " %lld", (long long)results[i]);
        }
        printf("%s\n", line);
    }
    (void)uos_call2(UOS_SYS_EXIT, 0, 0);
    for (;;) {}
}

/* On runtimes without WAITPID, only call WAIT after observing a finished
 * child. A blocking wait on a running child would bypass the deadline. */
static int64_t try_reap(uint64_t pid, int *status, bool *poll_only)
{
    if (!*poll_only) {
        int64_t done = uos_call4(UOS_SYS_WAITPID, pid, (uintptr_t)status, UOS_WNOHANG, 0);
        if (done != UOS_ERROR) { return done; }
        *poll_only = true;
    }
    struct uos_child_info info;
    int64_t result = uos_child_poll(pid, &info);
    if (result || !info.finished) { return result; }
    result = uos_wait(pid);
    if (result < 0) { return result; }
    *status = (int)result;
    return (int64_t)pid;
}

static enum input_result wait_for_input(uint64_t pid, unsigned *faults)
{
    int64_t deadline = uos_time_ms() + TIMEOUT_MS;
    int status = 0;
    bool stopped = false, poll_only = false;
    for (;;) {
        int64_t done = try_reap(pid, &status, &poll_only);
        if (done == (int64_t)pid) { break; }
        if (done < 0) { return INPUT_UNREAPED; }
        if (uos_time_ms() >= deadline && !stopped) {
            (void)uos_signal_send(pid, UOS_SIGTERM);
            (void)uos_child_cancel(pid);
            stopped = true;
            deadline = uos_time_ms() + 2000;
        } else if (stopped && uos_time_ms() >= deadline) {
            return INPUT_UNREAPED;
        }
        (void)uos_yield();
    }
    if (status) { ++*faults; }
    return stopped ? INPUT_TIMED_OUT : INPUT_EXITED;
}

static enum input_result execute(const struct input *in, bool report, unsigned *faults)
{
    int64_t pid = uos_fork();
    if (pid == 0) { child(in, report); }
    if (pid < 0) { return INPUT_UNREAPED; }
    return wait_for_input((uint64_t)pid, faults);
}

static int verify_wait_budget(void)
{
    int64_t pid = uos_fork();
    if (pid == 0) {
        int64_t until = uos_time_ms() + 4000;
        while (uos_time_ms() < until) { (void)uos_yield(); }
        return 0;
    }
    unsigned faults = 0;
    struct uos_child_info info;
    if (pid < 0 || wait_for_input((uint64_t)pid, &faults) != INPUT_TIMED_OUT || faults != 1 ||
        uos_child_poll((uint64_t)pid, &info) != UOS_ECHILD) {
        return 1;
    }
    uos_puts("PASS: SYSFUZZ wait budget cancelled and reaped a yielding child.\n");
    return 0;
}

/* Blocks reached, from /proc/kcov; -1 without a coverage kernel. */
static int64_t kernel_blocks(void)
{
    char text[64];
    int64_t fd = uos_open("/proc/kcov", UOS_READ);
    if (fd < 0) { return -1; }
    int64_t n = uos_read((uint64_t)fd, text, sizeof(text) - 1);
    (void)uos_close((uint64_t)fd);
    if (n <= 0) { return -1; }
    text[n] = 0;
    if (strncmp(text, "blocks ", 7) || !strstr(text, "enabled 1")) { return -1; }
    return (int64_t)strtoull(text + 7, NULL, 10);
}

static void prepare_tree(void)
{
    (void)uos_mkdir("/tmp/fz");
    (void)uos_mkdir("/tmp/fz/d");
    int64_t fd = uos_open("/tmp/fz/a", UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (fd >= 0) {
        (void)uos_write_file((uint64_t)fd, "sysfuzz\n", 8);
        (void)uos_close((uint64_t)fd);
    }
}

static int campaign(unsigned seconds, uint64_t seed)
{
    rng = seed ? seed : 0x9e3779b97f4a7c15u;
    prepare_tree();
    int64_t start_blocks = kernel_blocks();
    bool guided = start_blocks >= 0;
    printf(
        "SYSFUZZ start seed=%llu syscalls=%u coverage=%s\n", (unsigned long long)rng, allowed_count,
        guided ? "on" : "off");
    int64_t until = uos_time_ms() + (int64_t)seconds * 1000;
    unsigned execs = 0, timeouts = 0, faults = 0;
    char text[TEXT];
    while (uos_time_ms() < until) {
        struct input in;
        if (!corpus_count || below(10) < 2) {
            random_input(&in);
        } else {
            in = corpus[below(corpus_count)];
            mutate(&in);
        }
        /* What prints is what runs, and it must fit one replay argument. */
        while (format_input(&in, text, sizeof(text)) >= sizeof(text) - 1 && in.count > 1) { --in.count; }
        printf("SYSFUZZ exec %s\n", text);
        int64_t before = guided ? kernel_blocks() : 0;
        enum input_result result = execute(&in, false, &faults);
        if (result == INPUT_UNREAPED) {
            uos_puts("FAIL: SYSFUZZ could not start or reap the child.\n");
            return 1;
        }
        if (result == INPUT_TIMED_OUT) { ++timeouts; }
        ++execs;
        int64_t after = guided ? kernel_blocks() : 0;
        if (guided && after > before) {
            if (corpus_count < CORPUS) {
                corpus[corpus_count++] = in;
            } else {
                corpus[below(CORPUS)] = in;
            }
            printf("SYSFUZZ new blocks=+%lld corpus=%u\n", (long long)(after - before), corpus_count);
        }
    }
    for (unsigned i = 0; i < corpus_count; ++i) {
        format_input(&corpus[i], text, sizeof(text));
        printf("SYSFUZZ corpus %s\n", text);
    }
    int64_t end_blocks = kernel_blocks();
    printf(
        "PASS: SYSFUZZ ran %u inputs in %u s: corpus=%u timeouts=%u child_faults=%u kernel_blocks=%lld "
        "new_blocks=%lld coverage=%s\n",
        execs, seconds, corpus_count, timeouts, faults, (long long)end_blocks,
        guided ? (long long)(end_blocks - start_blocks) : 0LL, guided ? "on" : "off");
    return 0;
}

/* Inputs from the console, one call per line (the console's lines hold 127
 * bytes): `go` runs the calls typed so far, `end` finishes. */
static int replay_console(void)
{
    char line[128];
    struct input in = {0};
    unsigned runs = 0, faults = 0;
    prepare_tree();
    uos_puts("SYSFUZZ ready: one call per line, go to run, end to finish\n");
    for (;;) {
        int64_t n = uos_readline(line, sizeof(line));
        if (n < 0) { return 1; }
        line[n < (int64_t)sizeof(line) ? n : (int64_t)sizeof(line) - 1] = 0;
        for (size_t end = strlen(line); end && (line[end - 1] == '\r' || line[end - 1] == ' ');) { line[--end] = 0; }
        if (!strcmp(line, "end")) { break; }
        if (!strcmp(line, "go")) {
            if (!in.count) {
                uos_puts("SYSFUZZ no calls to run\n");
                continue;
            }
            enum input_result result = execute(&in, true, &faults);
            if (result == INPUT_UNREAPED) { return 1; }
            printf(
                "SYSFUZZ replayed %u calls; the kernel survived (%s)\n", in.count,
                result == INPUT_EXITED ? "child exited" : "child stopped");
            ++runs;
            in.count = 0;
            continue;
        }
        const char *rest = in.count < CALLS ? parse_call(line, &in.call[in.count]) : NULL;
        if (!rest || *rest) {
            printf("SYSFUZZ bad call: %s\n", line);
            in.count = 0;
            continue;
        }
        ++in.count;
    }
    printf("PASS: SYSFUZZ replayed %u inputs from the console\n", runs);
    return 0;
}

int app_main(void)
{
    char mode[16], value[TEXT], seed[24] = "0";
    unsigned argc = uos_argc();
    if (argc == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "check-wait")) { return verify_wait_budget(); }
    build_allowed();
    if (argc >= 3 && uos_arg(1, mode, sizeof(mode)) > 0 && uos_arg(2, value, sizeof(value)) > 0) {
        if (!strcmp(mode, "run") && (argc == 3 || (argc == 4 && uos_arg(3, seed, sizeof(seed)) > 0))) {
            unsigned long seconds = strtoul(value, NULL, 10);
            if (seconds >= 1 && seconds <= 3600) { return campaign((unsigned)seconds, strtoull(seed, NULL, 10)); }
        }
        struct input in;
        if (!strcmp(mode, "replay") && argc == 3 && !strcmp(value, "-")) { return replay_console(); }
        if (!strcmp(mode, "replay") && argc == 3 && parse_input(value, &in)) {
            prepare_tree();
            unsigned faults = 0;
            enum input_result result = execute(&in, true, &faults);
            if (result == INPUT_UNREAPED) { return 1; }
            printf(
                "PASS: SYSFUZZ replayed %u calls; the kernel survived (%s)\n", in.count,
                result == INPUT_EXITED ? (faults ? "child faulted" : "child exited") : "child stopped");
            return 0;
        }
    }
    uos_puts("Usage: sysfuzz run SECONDS [SEED] | sysfuzz replay INPUT|-\n");
    return 2;
}
