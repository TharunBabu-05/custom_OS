/* Host tests for the tracing language and the probe verifier (task 617). */
#include "host_assert.h"
#include "trace_script.h"
#include <stdio.h>
#include <string.h>

static struct probe_map map;
static void
fire(const struct trace_script *s, uint64_t code, uint64_t value, uint64_t cpu, uint64_t elapsed, uint64_t caller)
{
    struct probe_context c = {{0}};
    c.field[PROBE_CODE] = code;
    c.field[PROBE_VALUE] = value;
    c.field[PROBE_CPU] = cpu;
    c.field[PROBE_ELAPSED] = elapsed;
    c.field[PROBE_CALLER] = caller;
    uint64_t counters[PROBE_COUNTERS] = {0};
    probe_run_map(&s->program, &c, counters, &map);
}
static const struct probe_map_entry *row(uint64_t key)
{
    for (unsigned i = 0; i < PROBE_MAP_KEYS; ++i) {
        if (map.entry[i].used && map.entry[i].key == key) { return &map.entry[i]; }
    }
    return NULL;
}
static unsigned rows(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < PROBE_MAP_KEYS; ++i) { n += map.entry[i].used; }
    return n;
}
static struct trace_script compile(const char *text)
{
    struct trace_script s;
    const char *error = "?";
    if (!trace_compile(text, &s, &error)) { fprintf(stderr, "%s: %s\n", text, error); }
    assert(trace_compile(text, &s, &error) && !error);
    memset(&map, 0, sizeof(map));
    return s;
}

int main(void)
{
    /* The ten one-line scripts. */
    struct trace_script s = compile("syscall count by code");
    for (unsigned i = 0; i < 30; ++i) { fire(&s, i % 3, 0, 0, 0, 0); }
    assert(s.kind == 0 && rows() == 3 && row(0)->count == 10 && row(2)->count == 10);

    s = compile("syscall hist elapsed");
    fire(&s, 1, 0, 0, 1, 0);
    fire(&s, 1, 0, 0, 1000, 0);
    fire(&s, 1, 0, 0, 1023, 0);
    assert(rows() == 1 && row(0)->count == 3 && row(0)->hist[1] == 1 && row(0)->hist[10] == 2 && row(0)->sum == 2024);

    s = compile("syscall if code == 5 hist elapsed");
    for (unsigned i = 0; i < 10; ++i) { fire(&s, i, 0, 0, 1u << i, 0); }
    assert(rows() == 1 && row(0)->count == 1 && row(0)->hist[6] == 1);

    s = compile("syscall sum elapsed by code");
    fire(&s, 7, 0, 0, 100, 0);
    fire(&s, 7, 0, 0, 50, 0);
    fire(&s, 8, 0, 0, 5, 0);
    assert(row(7)->sum == 150 && row(7)->count == 2 && row(8)->sum == 5);

    s = compile("irq count by code");
    for (unsigned i = 0; i < 100; ++i) { fire(&s, i % 10 ? 30 : 79, 0, 0, 0, 0); }
    assert(row(30)->count == 90 && row(79)->count == 10 && s.kind == 1);

    s = compile("fault count by cpu");
    for (unsigned i = 0; i < 8; ++i) { fire(&s, 0x96000045, 0x1000, i % 4, 0, 0); }
    assert(rows() == 4 && row(3)->count == 2 && s.kind == 3);

    s = compile("lock sum elapsed by code");
    fire(&s, 0x40001000, 1, 0, 300, 0);
    fire(&s, 0x40001000, 2, 0, 200, 0);
    fire(&s, 0x40002000, 1, 0, 7, 0);
    assert(row(0x40001000)->sum == 500 && row(0x40002000)->sum == 7 && s.kind == 7);

    s = compile("lock hist elapsed");
    fire(&s, 1, 0, 0, 0, 0);
    fire(&s, 1, 0, 0, 1ULL << 50, 0);
    assert(row(0)->hist[0] == 1 && row(0)->hist[PROBE_MAP_BUCKETS - 1] == 1);

    s = compile("switch count by value");
    for (unsigned pid = 1; pid <= 5; ++pid) {
        for (unsigned j = 0; j < pid; ++j) { fire(&s, 0, pid, 0, 0, 0); }
    }
    assert(rows() == 5 && row(5)->count == 5 && s.kind == 2);

    s = compile("syscall count by caller");
    fire(&s, 1, 0, 0, 0, 0x40080123);
    fire(&s, 2, 0, 0, 0, 0x40080123);
    fire(&s, 3, 0, 0, 0, 0x40090000);
    assert(rows() == 2 && row(0x40080123)->count == 2);

    /* Filters with each operator, and a full map. */
    s = compile("reclaim if value > 10 sum value");
    fire(&s, 0, 5, 0, 0, 0);
    fire(&s, 0, 20, 0, 0, 0);
    assert(row(0)->sum == 20);
    s = compile("rx if code != 0x800 count by code");
    fire(&s, 0x800, 0, 0, 0, 0);
    fire(&s, 0x86dd, 0, 0, 0, 0);
    assert(rows() == 1 && row(0x86dd)->count == 1);
    s = compile("kswitch if cpu < 2 count by cpu");
    for (unsigned i = 0; i < 4; ++i) { fire(&s, 0, 0, i, 0, 0); }
    assert(rows() == 2);
    s = compile("syscall count by code");
    for (unsigned i = 0; i < PROBE_MAP_KEYS + 5; ++i) { fire(&s, i, 0, 0, 0, 0); }
    assert(rows() == PROBE_MAP_KEYS && map.dropped == 5);

    /* Scripts the compiler refuses. */
    static const char *const bad[] = {
        "",
        "nothing count",
        "syscall",
        "syscall tally",
        "syscall sum",
        "syscall hist bogus",
        "syscall count by",
        "syscall count by pid",
        "syscall if code count",
        "syscall if code ~ 3 count",
        "syscall if code == x count",
        "syscall if code == 4294967296 count",
        "syscall count by code extra",
        "syscall count extra"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        struct trace_script out;
        const char *error = NULL;
        assert(!trace_compile(bad[i], &out, &error) && error);
    }

    /* Twenty unsafe programs the verifier rejects. */
    typedef struct probe_instruction I;
    static const struct {
        unsigned count;
        I code[6];
    } unsafe[] = {
        {0, {{PROBE_EXIT, 0, 0, 0, 0}}}, /* empty */
        {1, {{PROBE_IMM, 0, 0, 0, 1}}}, /* no exit */
        {2, {{PROBE_IMM, 8, 0, 0, 1}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* bad register */
        {2, {{PROBE_MAP_COUNT, 0, 1, 0, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* key unset */
        {3, {{PROBE_IMM, 1, 0, 0, 0}, {PROBE_MAP_SUM, 2, 1, 0, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* value unset */
        {2, {{PROBE_CONTEXT, 0, 0, 0, PROBE_FIELDS}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* field out of range */
        {3, {{PROBE_IMM, 0, 0, 0, 0}, {PROBE_JZ, 0, 0, 0, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* backward jump */
        {3, {{PROBE_IMM, 0, 0, 0, 0}, {PROBE_JZ, 0, 0, 0, 9}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* jump past the end */
        {2, {{PROBE_LOOP, 0, 0, 1, 1}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* loop forward */
        {3, {{PROBE_IMM, 0, 0, 0, 0}, {PROBE_LOOP, 0, 0, 17, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* loop too long */
        {4, {{PROBE_IMM, 0, 0, 0, 0}, {PROBE_LOOP, 0, 0, 1, 0}, {PROBE_LOOP, 0, 0, 1, 0}, {PROBE_EXIT, 0, 0, 0, 0}}},
        {3, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_COUNT, 0, 0, 0, PROBE_COUNTERS}, {PROBE_EXIT, 0, 0, 0, 0}}},
        {2, {{PROBE_LOAD, 0, 0, 0, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* stack slot unset */
        {3, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_SAVE, 0, 0, 0, PROBE_STACK}, {PROBE_EXIT, 0, 0, 0, 0}}},
        {3, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_HISTOGRAM, 0, 0, 64, 0}, {PROBE_EXIT, 0, 0, 0, 0}}},
        {2, {{99, 0, 0, 0, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* unknown op */
        {2, {{PROBE_IMM, 0, 1, 0, 1}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* stray source */
        {3, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_MAP_COUNT, 0, 0, 1, 0}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* stray aux */
        {3, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_NE, 0, 1, 0, 2}, {PROBE_EXIT, 0, 0, 0, 0}}}, /* compare with a source */
        {2, {{PROBE_IMM, 0, 0, 0, 1}, {PROBE_EXIT, 1, 0, 0, 0}}}, /* exit with operands */
    };
    unsigned rejected = 0;
    for (unsigned i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        struct probe_program p = {.count = unsafe[i].count};
        memcpy(p.code, unsafe[i].code, sizeof(unsafe[i].code));
        if (probe_verify(&p)) { fprintf(stderr, "unsafe program %u accepted\n", i); }
        rejected += !probe_verify(&p);
    }
    assert(rejected == 20 && sizeof(unsafe) / sizeof(unsafe[0]) == 20);
    assert(
        probe_bucket(0) == 0 && probe_bucket(1) == 1 && probe_bucket(2) == 2 && probe_bucket(3) == 2 &&
        probe_bucket(UINT64_MAX) == PROBE_MAP_BUCKETS - 1);
    printf(
        "PASS: ten tracing scripts aggregate counts, sums and log2 histograms by key, filters work with every "
        "operator, a full map counts drops, %zu bad scripts are refused and the verifier rejects 20 unsafe "
        "programs.\n",
        sizeof(bad) / sizeof(bad[0]));
    return 0;
}
