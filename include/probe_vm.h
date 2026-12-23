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
    PROBE_HISTOGRAM
};
enum {
    PROBE_CODE,
    PROBE_VALUE,
    PROBE_CPU,
    PROBE_INTERFACE,
    PROBE_PROTOCOL,
    PROBE_SOURCE_PORT,
    PROBE_TARGET_PORT,
    PROBE_FIELDS
};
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
#endif
