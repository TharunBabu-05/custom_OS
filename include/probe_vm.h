#ifndef OUROS_PROBE_VM_H
#define OUROS_PROBE_VM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { PROBE_INSNS = 64, PROBE_REGS = 8, PROBE_STACK = 8, PROBE_COUNTERS = 8, PROBE_LOOP_MAX = 16 };
enum probe_op {
    PROBE_EXIT,
    PROBE_IMM,
    PROBE_CONTEXT,
    PROBE_MOV,
    PROBE_ADD,
    PROBE_AND,
    PROBE_SAVE,
    PROBE_LOAD,
    PROBE_EQ,
    PROBE_JZ,
    PROBE_LOOP,
    PROBE_COUNT,
    PROBE_HISTOGRAM,
    /* Task 617: comparisons against imm, and per-key maps (key in src). */
    PROBE_NE,
    PROBE_LT,
    PROBE_GT,
    PROBE_MAP_COUNT, /* map[src].count += 1 */
    PROBE_MAP_SUM, /* map[src].sum += dst */
    PROBE_MAP_HIST /* map[src].hist[log2(dst)] += 1 */
};
enum {
    PROBE_CODE,
    PROBE_VALUE,
    PROBE_CPU,
    PROBE_INTERFACE,
    PROBE_PROTOCOL,
    PROBE_SOURCE_PORT,
    PROBE_TARGET_PORT,
    PROBE_ELAPSED, /* task 617: tracepoint duration in counter ticks */
    PROBE_CALLER, /* task 617: the tracepoint's call site, a stack key */
    PROBE_FIELDS
};
/* Per-key aggregation for tracing scripts (task 617). A key that finds no
 * free entry is counted in dropped. Bucket b holds values in [2^(b-1), 2^b). */
enum { PROBE_MAP_KEYS = 32, PROBE_MAP_BUCKETS = 40 };
struct probe_map_entry {
    uint64_t key, count, sum, hist[PROBE_MAP_BUCKETS];
    bool used;
};
struct probe_map {
    struct probe_map_entry entry[PROBE_MAP_KEYS];
    uint64_t dropped;
};
unsigned probe_bucket(uint64_t value);
enum { PROBE_SYSCALL, PROBE_RX, PROBE_HOOKS };
/* Eight-byte encoded instruction: op,dst,src,aux, imm32 (little endian).
 * Stack slots and registers hold unsigned integers. No pointer type,
 * indirect access, writes to context or general kernel helper calls. */
struct probe_instruction {
    uint8_t op, dst, src, aux;
    uint32_t imm;
};
struct probe_program {
    unsigned count;
    struct probe_instruction code[PROBE_INSNS];
};
struct probe_context {
    uint64_t field[PROBE_FIELDS];
};
bool probe_decode(const void *image, size_t bytes, struct probe_program *);
bool probe_verify(const struct probe_program *);
/* Use only verified programs and private, caller-owned counters. */
void probe_run(const struct probe_program *, const struct probe_context *, uint64_t out[PROBE_COUNTERS]);
/* As probe_run, and the map instructions update map (none when NULL). */
void probe_run_map(
    const struct probe_program *, const struct probe_context *, uint64_t out[PROBE_COUNTERS], struct probe_map *map);
#endif
