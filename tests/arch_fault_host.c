/* The AArch64 trap and fault decoding of the architecture interface
 * (include/arch_aarch64.h) against the ESR_EL1 expressions the shared core
 * used before ADR 0007 stage 2. Every combination of exception class,
 * vector and low 16 syndrome bits is checked, so each predicate the fault
 * path in kernel/process/process.c derives is the same as before. */
#include "arch.h"
#include <assert.h>
#include <stdio.h>

uint64_t mmu_kernel_return_pstate(void) { return 0x3c5; }

struct old_fault {
    bool cow, legacy, mmap, stack, write;
};

/* The pre-interface expressions, copied from dispatch_user_exception. */
static struct old_fault old_predicates(uint64_t esr, bool executable)
{
    unsigned ec = (unsigned)(esr >> 26) & 63;
    bool data_abort = ec == 0x24;
    unsigned translation = esr & 0x5bf;
    bool translation_fault = !(esr & (1u << 10)) && (esr & 63) >= 5 && (esr & 63) <= 7;
    return (struct old_fault){
        .cow = data_abort && (esr & 0x7ff) == 0x4f,
        .legacy = translation_fault && (data_abort || (ec == 0x20 && executable)),
        .mmap = (ec == 0x20 && translation_fault) ||
            (data_abort &&
             ((translation >= 5 && translation <= 7) || translation == 11 || (esr & 0x7ff) == 0x4e ||
              (esr & 0x7ff) == 0x4f)),
        .stack = data_abort && (translation == 6 || translation == 7),
        .write = data_abort && (esr & 0x40)};
}

/* The same decisions through the interface, as process.c makes them now. */
static struct old_fault new_predicates(const struct exception_frame *f, bool executable)
{
    enum arch_trap trap = arch_frame_trap(f);
    bool data_abort = trap == ARCH_TRAP_DATA_ABORT, code_abort = trap == ARCH_TRAP_INSTRUCTION_ABORT;
    struct arch_fault fault = arch_frame_fault(f);
    bool resolvable = fault.address_valid && !fault.table_walk && !fault.cache_maintenance;
    bool store = resolvable && fault.write && !fault.external;
    bool missing = fault.kind == ARCH_FAULT_TRANSLATION && fault.level >= 1;
    bool translation_fault = fault.address_valid && missing;
    return (struct old_fault){
        .cow = data_abort && store && fault.kind == ARCH_FAULT_PERMISSION && fault.level == 3,
        .legacy = translation_fault && (data_abort || (code_abort && executable)),
        .mmap = (code_abort && translation_fault) ||
            (data_abort && resolvable &&
             (missing || (fault.kind == ARCH_FAULT_ACCESS_FLAG && fault.level == 3) ||
              (store && fault.kind == ARCH_FAULT_PERMISSION && fault.level >= 2))),
        .stack = data_abort && resolvable && missing && fault.level >= 2,
        .write = data_abort && fault.write};
}

static unsigned old_latency(const struct exception_frame *f)
{
    unsigned ec = (unsigned)(f->esr >> 26) & 63;
    return f->vector == 9                  ? 1
        : f->vector != 8                   ? 6
        : ec == 0x15 && !(f->esr & 0xffff) ? 0
        : ec == 0x24                       ? 2
        : ec == 0x20                       ? 3
        : ec == 0x07                       ? 4
                                           : 6;
}

static unsigned new_latency(const struct exception_frame *f)
{
    enum arch_trap trap = arch_frame_trap(f);
    return trap == ARCH_TRAP_IRQ              ? 1
        : trap == ARCH_TRAP_SYSCALL           ? 0
        : trap == ARCH_TRAP_DATA_ABORT        ? 2
        : trap == ARCH_TRAP_INSTRUCTION_ABORT ? 3
        : trap == ARCH_TRAP_FP                ? 4
                                              : 6;
}

int main(void)
{
    static const unsigned vectors[] = {0, 4, 8, 9, 10, 11};
    unsigned checked = 0;
    for (unsigned v = 0; v < sizeof(vectors) / sizeof(*vectors); ++v) {
        for (unsigned ec = 0; ec < 64; ++ec) {
            for (unsigned iss = 0; iss < 0x10000; ++iss) {
                for (unsigned high = 0; high < 2; ++high) {
                    struct exception_frame f = {
                        .vector = vectors[v],
                        .esr = (uint64_t)ec << 26 | 1u << 25 | (uint64_t)high << 16 | iss,
                        .far = 0x40123456};
                    bool lower = f.vector == 8 || f.vector == 9;
                    /* Debug traps and the FP and syscall tests the core makes. */
                    enum arch_trap trap = arch_frame_trap(&f);
                    if (lower) {
                        assert((f.vector == 8 && ec == 0x34) == (trap == ARCH_TRAP_WATCHPOINT));
                        assert((f.vector == 8 && ec == 0x3c) == (trap == ARCH_TRAP_BREAKPOINT));
                        assert((f.vector == 8 && ec == 0x32) == (trap == ARCH_TRAP_STEP));
                        assert((f.vector == 9) == (trap == ARCH_TRAP_IRQ));
                        assert((f.vector == 8 && ec == 0x07) == (trap == ARCH_TRAP_FP));
                        assert((f.vector == 8 && ec == 0x15 && !(f.esr & 0xffff)) == (trap == ARCH_TRAP_SYSCALL));
                    } else {
                        assert(trap == ARCH_TRAP_OTHER);
                    }
                    assert(old_latency(&f) == new_latency(&f));
                    if (f.vector == 8 && iss < 0x800 && !high) {
                        for (unsigned executable = 0; executable < 2; ++executable) {
                            struct old_fault a = old_predicates(f.esr, executable), b = new_predicates(&f, executable);
                            assert(
                                a.cow == b.cow && a.legacy == b.legacy && a.mmap == b.mmap && a.stack == b.stack &&
                                a.write == b.write);
                            ++checked;
                        }
                    }
                    uint64_t syndrome = arch_frame_syndrome(&f);
                    assert(
                        arch_syndrome_has_address(syndrome) ==
                        ((ec == 0x20 || ec == 0x24) && !(syndrome & (1ULL << 10))));
                    unsigned fsc = (unsigned)syndrome & 63;
                    for (unsigned instruction = 0; instruction < 2; ++instruction) {
                        assert(
                            arch_syndrome_permission_fault(syndrome, instruction) ==
                            (ec == (instruction ? 0x20u : 0x24u) && fsc >= 13 && fsc <= 15));
                    }
                }
            }
        }
    }
    /* Frame helpers keep the condition flags and the user status. */
    struct exception_frame f = {.spsr = 0xf00003c5u | 1ULL << 21}, g;
    arch_frame_keep_user_status(&g, &f);
    assert(g.spsr == 0xf0000340u && arch_frame_to_user(&g));
    f.spsr = 0x1234500000000000ULL | 0x3c5;
    arch_frame_keep_user_status(&g, &f);
    assert(g.spsr == 0x340 && !arch_frame_to_user(&f));
    arch_frame_init_user(&g, 0x40001000);
    assert(g.elr == 0x40001000 && g.spsr == 0x340 && !g.x[0]);
    arch_frame_restart_syscall(&g);
    assert(arch_frame_pc(&g) == 0x40000ffc);
    arch_frame_set_debug(&g, true, true);
    assert(arch_frame_stepping(&g) && !(g.spsr & (1u << 9)));
    arch_frame_set_debug(&g, false, true);
    assert(!arch_frame_stepping(&g) && (g.spsr & (1u << 9)));
    arch_frame_return_to_kernel(&g, 0x1000);
    assert(g.elr == 0x1000 && !arch_frame_to_user(&g));
    printf("PASS: AArch64 trap and fault decoding matches the former ESR checks (%u fault cases).\n", checked);
    return 0;
}
