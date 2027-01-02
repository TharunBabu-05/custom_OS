/* AArch64 implementation of the architecture interface (see arch.h). Only
 * arch.h includes this header. Every operation is the code the shared core
 * used inline before ADR 0007 stage 2, moved here unchanged. */
#ifndef OUROS_ARCH_AARCH64_H
#define OUROS_ARCH_AARCH64_H
#include "mmu.h"

#define ARCH_PTE_ADDRESS_MASK MMU_OUTPUT_MASK
#define ARCH_PTE_ADDRESS_SHIFT 0
#define ARCH_PTE_TABLE_BITS UINT64_C(3)
#define ARCH_PTE_VALID_BIT UINT64_C(1)
#define ARCH_PTE_ACCESSED_BIT (UINT64_C(1) << 10)
#define ARCH_PTE_WRITE_BIT (UINT64_C(1) << 7)
#define ARCH_PTE_READONLY_BITS ARCH_PTE_WRITE_BIT
#define ARCH_PTE_EXEC_BIT (UINT64_C(1) << 54)
#define ARCH_PTE_EXEC_BITS UINT64_C(0)

static inline uint64_t arch_user_pte_map(uint64_t physical, bool writable, bool executable, bool huge)
{
    uint64_t entry = mmu_page_descriptor(physical, writable ? MMU_RW : MMU_RO);
    if (!entry) { return 0; }
    entry |= (UINT64_C(1) << 6) | (UINT64_C(1) << 11); /* EL0, non-global */
    if (executable) { entry &= ~ARCH_PTE_EXEC_BIT; }
    return huge ? entry & ~UINT64_C(2) : entry;
}

static inline bool arch_user_pte_is_block(uint64_t entry) { return (entry & 3) == 1; }

/* The frame vectors.S saves: x0..x30, ELR_EL1, SPSR_EL1, ESR_EL1, FAR_EL1
 * and the vector slot (8 = synchronous and 9 = IRQ from a lower EL). */
struct exception_frame {
    uint64_t x[31], elr, spsr, esr, far, vector;
};
_Static_assert(sizeof(struct exception_frame) == 288, "vector frame size");
_Static_assert(offsetof(struct exception_frame, elr) == 248, "vector ELR offset");

/* AAPCS64 procedure-call context for task_context_switch: x19..x30 and SP.
 * Context transfers only at explicit calls, not at arbitrary interrupted
 * instructions. SIMD disabled. */
struct task_context {
    uint64_t x[12], sp;
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};
_Static_assert(offsetof(struct task_context, sp) == 96, "context SP offset");
#ifdef OUROS_DEBUG_MEMORY
_Static_assert(offsetof(struct task_context, guard_address) == 104, "context guard pointer offset");
#endif

uint64_t mmu_kernel_return_pstate(void);

enum {
    ARCH_SYSCALL_ARGS = 8,
    ARCH_FRAME_REGISTERS = 31,
    ARCH_CORE_ID = 183, /* UOS_CORE_AARCH64, the ELF machine number */
    ARCH_SYSCALL_REGISTER = 8,
    ARCH_KSTACK_SHIFT = 16, /* 64 KiB kernel stacks, as large as the boot stack; vectors.S tests this bit */
    ARCH_VECTOR_SYNC = 8,
    ARCH_VECTOR_IRQ = 9
};
/* SPSR_EL1 values: EL0t with D, A and F masked, as every new user frame
 * starts; the NZCV condition flags; PSTATE.SS and PSTATE.D. */
#define ARCH_USER_STATUS 0x340
#define ARCH_STATUS_FLAGS 0xf0000000ULL
#define ARCH_STATUS_STEP (1ULL << 21)
#define ARCH_STATUS_DEBUG_MASK (1ULL << 9)
/* irq_save() returns DAIF; I masks IRQs. */
#define ARCH_IRQ_MASKED(flags) (((flags) & 0x80) != 0)
#define ARCH_IRQ_MASKED_STATE 0x80u
/* TTBR0 covers 39 bits of user address space (T0SZ = 25). */
#define ARCH_USER_ADDRESS_LIMIT (1ULL << 39)

#define ARCH_SYSCALL_NUMBER(f) ((f)->x[ARCH_SYSCALL_REGISTER])
#define ARCH_SYSCALL_ARG(f, n) ((f)->x[(n)])
#define ARCH_SYSCALL_RESULT(f) ((f)->x[0])
#define ARCH_CALL_ARG(f, n) ((f)->x[(n)])

static inline const uint64_t *arch_syscall_args(const struct exception_frame *f) { return f->x; }
static inline const uint64_t *arch_frame_registers(const struct exception_frame *f) { return f->x; }
static inline uint64_t arch_frame_pc(const struct exception_frame *f) { return f->elr; }
/* The frame pointer, and where a frame record keeps the caller's frame
 * pointer and return address relative to it. */
static inline uint64_t arch_frame_fp(const struct exception_frame *f) { return f->x[29]; }
/* The link register: a leaf function's return address (0 if none). */
static inline uint64_t arch_frame_link(const struct exception_frame *f) { return f->x[30]; }
enum { ARCH_FRAME_RECORD_NEXT = 0, ARCH_FRAME_RECORD_RETURN = 8 };
static inline void arch_frame_set_pc(struct exception_frame *f, uint64_t pc) { f->elr = pc; }
static inline void arch_frame_set_return_address(struct exception_frame *f, uint64_t pc) { f->x[30] = pc; }
static inline uint64_t arch_frame_status(const struct exception_frame *f) { return f->spsr; }
static inline void arch_frame_init_user(struct exception_frame *f, uint64_t pc)
{ *f = (struct exception_frame){.elr = pc, .spsr = ARCH_USER_STATUS}; }
static inline void arch_frame_keep_user_status(struct exception_frame *f, const struct exception_frame *from)
{ f->spsr = (from->spsr & ARCH_STATUS_FLAGS) | ARCH_USER_STATUS; }
static inline void arch_frame_restore_user(struct exception_frame *f, const struct exception_frame *saved)
{
    arch_frame_init_user(f, saved->elr);
    for (unsigned i = 0; i < 31; ++i) { f->x[i] = saved->x[i]; }
    arch_frame_keep_user_status(f, saved);
}
/* ELR_EL1 points after the SVC; stepping back re-executes it. */
static inline void arch_frame_restart_syscall(struct exception_frame *f) { f->elr -= 4; }
static inline bool arch_frame_to_user(const struct exception_frame *f) { return !(f->spsr & 15); }
static inline void arch_frame_return_to_kernel(struct exception_frame *f, uint64_t pc)
{
    f->elr = pc;
    f->spsr = mmu_kernel_return_pstate();
}

static inline enum arch_trap arch_frame_trap(const struct exception_frame *f)
{
    if (f->vector == ARCH_VECTOR_IRQ) { return ARCH_TRAP_IRQ; }
    if (f->vector != ARCH_VECTOR_SYNC) { return ARCH_TRAP_OTHER; }
    switch ((unsigned)(f->esr >> 26) & 63) {
        case 0x15: return (f->esr & 0xffff) ? ARCH_TRAP_FAULT : ARCH_TRAP_SYSCALL; /* SVC #0 only */
        case 0x07: return ARCH_TRAP_FP;
        case 0x20: return ARCH_TRAP_INSTRUCTION_ABORT;
        case 0x24: return ARCH_TRAP_DATA_ABORT;
        case 0x32: return ARCH_TRAP_STEP;
        case 0x34: return ARCH_TRAP_WATCHPOINT;
        case 0x3c: return ARCH_TRAP_BREAKPOINT;
        default: return ARCH_TRAP_FAULT;
    }
}

/* ISS of a data or instruction abort: DFSC/IFSC in bits 0-5, WnR 6, S1PTW
 * 7, CM 8, EA 9 and FnV 10. Bits 6 and 8 are RES0 for instruction aborts. */
static inline struct arch_fault arch_syndrome_fault(uint64_t syndrome, uint64_t address)
{
    unsigned status = (unsigned)syndrome & 63;
    struct arch_fault fault = {
        .address = address,
        .kind = ARCH_FAULT_OTHER,
        .level = status & 3,
        .write = (syndrome & (1u << 6)) != 0,
        .address_valid = !(syndrome & (1u << 10)),
        .table_walk = (syndrome & (1u << 7)) != 0,
        .cache_maintenance = (syndrome & (1u << 8)) != 0,
        .external = (syndrome & (1u << 9)) != 0};
    switch (status >> 2) {
        case 1: fault.kind = ARCH_FAULT_TRANSLATION; break;
        case 2: fault.kind = ARCH_FAULT_ACCESS_FLAG; break;
        case 3: fault.kind = ARCH_FAULT_PERMISSION; break;
        default: fault.level = 0; break;
    }
    return fault;
}
static inline struct arch_fault arch_frame_fault(const struct exception_frame *f)
{ return arch_syndrome_fault(f->esr, f->far); }
static inline uint64_t arch_frame_syndrome(const struct exception_frame *f) { return f->esr; }
static inline uint64_t arch_frame_fault_address(const struct exception_frame *f) { return f->far; }
/* FAR_EL1 is valid for a data or instruction abort from EL0 unless FnV. */
static inline bool arch_syndrome_has_address(uint64_t syndrome)
{
    unsigned class = (unsigned)(syndrome >> 26);
    return (class == 0x20 || class == 0x24) && !(syndrome & (1ULL << 10));
}
/* A permission fault at level 1-3 from an EL0 instruction fetch or data access. */
static inline bool arch_syndrome_permission_fault(uint64_t syndrome, bool instruction)
{
    unsigned class = (unsigned)(syndrome >> 26), status = (unsigned)syndrome & 63;
    return class == (instruction ? 0x20u : 0x24u) && status >= 13 && status <= 15;
}

/* PSTATE.D masks debug exceptions; PSTATE.SS arms one software step. */
static inline void arch_frame_set_debug(struct exception_frame *f, bool enabled, bool step)
{
    f->spsr &= ~ARCH_STATUS_STEP;
    if (enabled) {
        f->spsr &= ~ARCH_STATUS_DEBUG_MASK;
        if (step) { f->spsr |= ARCH_STATUS_STEP; }
    } else {
        f->spsr |= ARCH_STATUS_DEBUG_MASK;
    }
}
static inline bool arch_frame_stepping(const struct exception_frame *f) { return (f->spsr & ARCH_STATUS_STEP) != 0; }

static inline void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer)
{ __asm__ volatile("mrs %0, sp_el0; mrs %1, tpidr_el0" : "=r"(*sp), "=r"(*thread_pointer)); }
static inline void arch_user_registers_restore(uint64_t sp, uint64_t thread_pointer)
{ __asm__ volatile("msr sp_el0, %0; msr tpidr_el0, %1" ::"r"(sp), "r"(thread_pointer) : "memory"); }

/* Translate page with EL0 permissions in the current regime (AT S1E0R/W). */
static inline bool arch_user_page_accessible(uint64_t page, bool write)
{
    uint64_t par;
    if (write) {
        __asm__ volatile("at s1e0w, %1\n isb\n mrs %0, par_el1" : "=r"(par) : "r"(page) : "memory");
    } else {
        __asm__ volatile("at s1e0r, %1\n isb\n mrs %0, par_el1" : "=r"(par) : "r"(page) : "memory");
    }
    return !(par & 1);
}
/* Unprivileged accesses keep EL0 permissions even when PAN is set. */
static inline uint64_t arch_user_load64(uint64_t address)
{
    uint64_t word;
    __asm__ volatile("ldtr %0,[%1]" : "=r"(word) : "r"(address) : "memory");
    return word;
}
static inline void arch_user_store64(uint64_t address, uint64_t word)
{ __asm__ volatile("sttr %0,[%1]" ::"r"(word), "r"(address) : "memory"); }
static inline unsigned char arch_user_load8(uint64_t address)
{
    uint32_t byte;
    __asm__ volatile("ldtrb %w0,[%1]" : "=r"(byte) : "r"(address) : "memory");
    return (unsigned char)byte;
}
static inline void arch_user_store8(uint64_t address, unsigned char value)
{
    uint32_t byte = value;
    __asm__ volatile("sttrb %w0,[%1]" ::"r"(byte), "r"(address) : "memory");
}

static inline uint64_t arch_address_space_current(void)
{
    uint64_t root;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(root));
    return root;
}

/* x30 is the eleventh saved register: task_context_switch returns there. */
static inline void arch_task_context_entry(struct task_context *context, uint64_t pc) { context->x[11] = pc; }

static inline void arch_cpu_relax(void) { __asm__ volatile("yield"); }
/* LDAR, not LDAPR: the handoff must also order against later loads on
 * CPUs with RCpc acquire. */
static inline uint32_t arch_load_acquire32(const uint32_t *word)
{
    uint32_t value;
    __asm__ volatile("ldar %w0, %1" : "=r"(value) : "Q"(*word) : "memory");
    return value;
}
/* RNDR (FEAT_RNG), retried while the CPU reports no entropy. */
static inline bool arch_random64(uint64_t *value)
{
    uint64_t isar;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar));
    if (!(isar >> 60)) { return false; }
    for (unsigned i = 0; i < 16; ++i) {
        unsigned valid;
        __asm__ volatile("mrs %0, S3_3_C2_C4_0; cset %w1, ne" : "=r"(*value), "=r"(valid)::"cc");
        if (valid) { return true; }
    }
    return false;
}
static inline void *arch_cpu_local(void)
{
    void *local;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(local));
    return local;
}
#endif
