/* uprof: a sampling profiler for one program (task 606).
 *
 *   uprof [-o PREFIX] PROGRAM [ARGS...]
 *   uprof burn MILLISECONDS        a known hot loop for tests
 *
 * The program runs as a debug child. The kernel samples it at every timer
 * interrupt that preempts it in user mode (its pc and up to seven return
 * addresses from its frame records). uprof resolves them with the
 * program's .SYM file, prints the functions that held the most samples,
 * and writes PREFIX.folded (collapsed stacks for flame graph tools) and
 * PREFIX.json (a Chrome trace that Perfetto opens). */
#include "native_dev.h"
#include <string.h>

enum { SYMBOL_BYTES = 65536, PATH_BYTES = 256, TOP = 10 };
static uint64_t samples[UOS_PROFILE_SAMPLES][UOS_PROFILE_DEPTH];
static unsigned char table[SYMBOL_BYTES];
static size_t table_bytes;
static uint32_t leaf_hits[UOS_PROFILE_SAMPLES];
static const char *leaf_names[UOS_PROFILE_SAMPLES];
static volatile uint64_t burn_sink;

static __attribute__((noinline)) void uprof_cold_setup(void)
{
    for (unsigned i = 0; i < 1000; ++i) { burn_sink += i * 3u; }
}
/* The hot loop the profiler test expects to dominate the samples. */
static __attribute__((noinline)) void uprof_hot_loop(int64_t until)
{
    while (uos_time_ms() < until) {
        for (unsigned i = 0; i < 200000; ++i) { burn_sink += i ^ (burn_sink >> 3); }
    }
}

static uint32_t u32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static void load_symbols(const char *program)
{
    char path[PATH_BYTES];
    size_t n = strlen(program), dot = 0;
    if (n + 5 > sizeof(path)) { return; }
    memcpy(path, program, n + 1);
    for (size_t i = 0; i < n; ++i) {
        if (path[i] == '/') {
            dot = 0;
        } else if (path[i] == '.') {
            dot = i;
        }
    }
    memcpy(path + (dot ? dot : n), ".SYM", 5);
    int64_t h = uos_open(path, UOS_READ);
    if (h < 0) { return; }
    size_t got = 0;
    for (int64_t n = 1; n > 0 && got < sizeof(table); got += (size_t)n) {
        size_t want = sizeof(table) - got;
        n = uos_read((uint64_t)h, table + got, want > 512 ? 512 : want); /* the kernel reads 512 bytes a call */
        if (n <= 0) { break; }
    }
    (void)uos_close((uint64_t)h);
    table_bytes = got > 8 && !memcmp(table, "OSYM", 4) ? got : 0;
}

/* The name of the function containing address, or NULL. */
static const char *symbol(uint64_t address)
{
    if (table_bytes < 8) { return NULL; }
    uint32_t count = u32(table + 4);
    if (count > (table_bytes - 8) / 16) { return NULL; }
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (u64(table + 8 + 16 * mid) <= address) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (!low) { return NULL; }
    const unsigned char *entry = table + 8 + 16 * (low - 1);
    size_t strings = 8 + 16 * (size_t)count, name = strings + u32(entry + 12);
    if (address - u64(entry) >= u32(entry + 8) || name >= table_bytes) { return NULL; }
    for (size_t i = name; i < table_bytes; ++i) {
        if (!table[i]) { return (const char *)table + name; }
    }
    return NULL;
}

/* Sample layout: pc, link register, then return addresses from frame
 * records. The link register only names the caller of a leaf function:
 * keep it when it resolves to a function other than the pc's and the next
 * frame's, and drop it otherwise. */
static void tidy(uint64_t *sample)
{
    const char *pc = symbol(sample[0]), *link = sample[1] ? symbol(sample[1] - 1) : NULL;
    const char *next = sample[2] ? symbol(sample[2] - 1) : NULL;
    if (!link || link == pc || link == next) {
        for (unsigned d = 1; d + 1 < UOS_PROFILE_DEPTH; ++d) { sample[d] = sample[d + 1]; }
        sample[UOS_PROFILE_DEPTH - 1] = 0;
    }
}

/* The function of frame depth (pc for 0, a return address otherwise). */
static const char *frame_name(const uint64_t *sample, unsigned depth, char scratch[24])
{
    uint64_t address = depth ? sample[depth] - 1 : sample[depth];
    const char *name = symbol(address);
    if (name) { return name; }
    snprintf(scratch, 24, "0x%llx", (unsigned long long)address);
    return scratch;
}

static bool write_all(uint64_t h, const char *text)
{
    for (size_t n = strlen(text); n;) {
        int64_t wrote = uos_write_file(h, text, n);
        if (wrote <= 0 || (uint64_t)wrote > n) {
            printf("uprof: write failed (%lld)\n", (long long)wrote);
            return false;
        }
        text += wrote;
        n -= (size_t)wrote;
    }
    return true;
}

static uint64_t create(const char *prefix, const char *suffix)
{
    char path[PATH_BYTES];
    snprintf(path, sizeof(path), "%s%s", prefix, suffix);
    int64_t h = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (h < 0) {
        printf("uprof: cannot write %s\n", path);
        return 0;
    }
    return (uint64_t)h;
}

static int compare_samples(const void *a, const void *b)
{
    const uint64_t *x = a, *y = b;
    for (unsigned d = UOS_PROFILE_DEPTH; d-- > 0;) {
        if (x[d] != y[d]) { return x[d] < y[d] ? -1 : 1; }
    }
    return 0;
}

/* PREFIX.folded: each distinct stack once, root first, with its count.
 * PREFIX.json: one slice per leaf function, 10 ms per sample. */
static bool write_outputs(const char *prefix, unsigned count, unsigned functions)
{
    qsort(samples, count, sizeof(samples[0]), compare_samples);
    uint64_t folded = create(prefix, ".folded"), json = folded ? create(prefix, ".json") : 0;
    bool good = folded && json;
    static char line[1024], previous[1024];
    char scratch[24];
    unsigned pending = 0;
    /* Stacks that differ only in addresses inside the same functions sort
     * next to each other and share one line. */
    for (unsigned i = 0; good && i <= count; ++i) {
        size_t at = 0;
        if (i < count) {
            unsigned depth = 0;
            while (depth < UOS_PROFILE_DEPTH && (depth == 0 || samples[i][depth])) { ++depth; }
            for (unsigned d = depth; d-- > 0 && at < sizeof(line) - 64;) {
                at += (size_t)snprintf(
                    line + at, sizeof(line) - at, "%s%s", at ? ";" : "", frame_name(samples[i], d, scratch));
            }
            line[at] = 0;
            if (pending && !strcmp(line, previous)) {
                ++pending;
                continue;
            }
        }
        if (pending) {
            size_t used = strlen(previous);
            snprintf(previous + used, sizeof(previous) - used, " %u\n", pending);
            good = write_all(folded, previous);
        }
        memcpy(previous, line, at + 1);
        pending = 1;
    }
    good = good && write_all(json, "{\"traceEvents\":[\n");
    uint64_t at = 0;
    for (unsigned k = 0; good && k < functions; ++k) {
        snprintf(
            line, sizeof(line), "%s{\"name\":\"%s\",\"ph\":\"X\",\"ts\":%llu,\"dur\":%llu,\"pid\":1,\"tid\":1}\n",
            k ? "," : "", leaf_names[k], (unsigned long long)at, (unsigned long long)leaf_hits[k] * 10000u);
        at += (uint64_t)leaf_hits[k] * 10000u;
        good = write_all(json, line);
    }
    good = good && write_all(json, "]}\n");
    if (folded) { (void)uos_close(folded); }
    if (json) { (void)uos_close(json); }
    if (good) { printf("uprof: wrote %s.folded and %s.json\n", prefix, prefix); }
    return good;
}

static unsigned report(unsigned count)
{
    unsigned names = 0;
    char scratch[24];
    for (unsigned i = 0; i < count; ++i) {
        const char *name = frame_name(samples[i], 0, scratch);
        if (name == scratch) { name = "[unknown]"; } /* unresolved addresses share one bucket */
        unsigned k = 0;
        while (k < names && strcmp(leaf_names[k], name)) { ++k; }
        if (k == names) { leaf_names[names++] = name; }
        ++leaf_hits[k];
    }
    for (unsigned shown = 0; shown < TOP && shown < names; ++shown) {
        unsigned best = shown;
        for (unsigned k = shown + 1; k < names; ++k) {
            if (leaf_hits[k] > leaf_hits[best]) { best = k; }
        }
        uint32_t hits = leaf_hits[best];
        const char *name = leaf_names[best];
        leaf_hits[best] = leaf_hits[shown];
        leaf_names[best] = leaf_names[shown];
        leaf_hits[shown] = hits;
        leaf_names[shown] = name;
        unsigned tenths = (unsigned)((uint64_t)hits * 1000 / count);
        printf("uprof: %3u.%u%% %5u %s\n", tenths / 10, tenths % 10, hits, name);
    }
    return names;
}

int app_main(void)
{
    char word[APP_ARG_BYTES], prefix[PATH_BYTES] = "uprof";
    unsigned argc = (unsigned)uos_argc(), first = 1;
    if (argc == 3 && uos_arg(1, word, sizeof(word)) > 0 && !strcmp(word, "burn")) {
        unsigned ms = 0;
        if (uos_arg(2, word, sizeof(word)) <= 0) { return 2; }
        for (const char *p = word; *p >= '0' && *p <= '9'; ++p) { ms = ms * 10 + (unsigned)(*p - '0'); }
        uprof_cold_setup();
        uprof_hot_loop(uos_time_ms() + ms);
        return 0;
    }
    if (argc >= 3 && uos_arg(1, word, sizeof(word)) > 0 && !strcmp(word, "-o")) {
        if (uos_arg(2, prefix, sizeof(prefix)) <= 0) { return 2; }
        first = 3;
    }
    struct app_args command = {0};
    if (argc <= first) {
        uos_puts("Usage: uprof [-o PREFIX] PROGRAM [ARGS...] | uprof burn MILLISECONDS\n");
        return 2;
    }
    for (unsigned i = first; i < argc; ++i) {
        if (uos_arg(i, word, sizeof(word)) < 0 || !dev_args_add(&command, word)) { return 2; }
    }
    int64_t child = uos_spawn_ex(&command, 300, NULL, UOS_SPAWN_DEBUG | UOS_SPAWN_INHERIT_STREAMS);
    if (child < 0) {
        printf("uprof: cannot start the program (%lld)\n", (long long)child);
        return 1;
    }
    uint64_t pid = (uint64_t)child;
    bool good = true, started = false;
    for (;;) {
        int64_t state = uos_ptrace(UOS_PTRACE_STATUS, pid, 0, 0);
        if (state == UOS_EOF) { break; }
        if (!state) {
            if (uos_sleep_ms(5)) {
                good = false;
                break;
            }
            continue;
        }
        if (state != UOS_DEBUG_ENTRY || started || uos_ptrace(UOS_PTRACE_PROFILE, pid, 0, 0) ||
            uos_ptrace(UOS_PTRACE_CONT, pid, 0, 0)) {
            printf("uprof: cannot profile the program (stop %lld)\n", (long long)state);
            good = false;
            break;
        }
        started = true;
    }
    int64_t count = good ? uos_ptrace(UOS_PTRACE_SAMPLES, pid, (uintptr_t)samples, UOS_PROFILE_SAMPLES) : -1;
    if (!good) { (void)uos_signal_send(pid, UOS_SIGTERM); }
    int64_t code = uos_wait(pid);
    if (count < 0) {
        printf("uprof: no samples (%lld)\n", (long long)count);
        return 1;
    }
    load_symbols(command.bytes);
    for (int64_t i = 0; i < count; ++i) { tidy(samples[i]); }
    printf(
        "uprof: %lld samples of %s, exit=%lld, symbols=%s\n", (long long)count, command.bytes, (long long)code,
        table_bytes ? "yes" : "none");
    if (!count) { return 1; }
    unsigned functions = report((unsigned)count);
    return write_outputs(prefix, (unsigned)count, functions) && code == 0 ? 0 : 1;
}
