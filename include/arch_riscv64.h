/* RV64 implementation of the inline architecture interface (arch.h), for the
 * shared core on RISC-V (kernel plan task 557, ADR 0007 stage 3). The frame
 * is the trap frame the RV64 entry code saves: x0..x31 as regs[], then the
 * supervisor CSRs. System calls use ecall with the number in a7, arguments
 * in a0..a5 and the result in a0. Only arch.h includes this header; the
 * out-of-line operations come from the RV64 layer. */
#ifndef OUROS_ARCH_RISCV64_H
#define OUROS_ARCH_RISCV64_H

enum { RV_RA = 1, RV_SP = 2, RV_TP = 4, RV_A0 = 10, RV_A7 = 17 };
enum { RV_SSTATUS_SPP = 1u << 8, RV_SCAUSE_INTERRUPT_SHIFT = 63 };
enum {
    RV_CAUSE_INSTRUCTION_MISALIGNED = 0,
    RV_CAUSE_INSTRUCTION_ACCESS = 1,
    RV_CAUSE_ILLEGAL = 2,
    RV_CAUSE_BREAKPOINT = 3,
    RV_CAUSE_LOAD_ACCESS = 5,
    RV_CAUSE_STORE_ACCESS = 7,
    RV_CAUSE_USER_ECALL = 8,
    RV_CAUSE_INSTRUCTION_PAGE = 12,
    RV_CAUSE_LOAD_PAGE = 13,
    RV_CAUSE_STORE_PAGE = 15
};

struct exception_frame {
    uint64_t regs[32];
    uint64_t sepc, sstatus, scause, stval;
};

struct task_context {
    uint64_t ra, sp, s[12];
    uint64_t entry;
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};

enum { ARCH_SYSCALL_ARGS = 6, ARCH_FRAME_REGISTERS = 32, ARCH_CORE_ID = 0 };
#define ARCH_USER_ADDRESS_LIMIT (1ULL << 38) /* Sv39 lower half */
#define ARCH_IRQ_MASKED(flags) (((flags) & 2) == 0) /* sstatus.SIE clear */

#define ARCH_SYSCALL_NUMBER(f) ((f)->regs[RV_A7])
#define ARCH_SYSCALL_ARG(f, n) ((f)->regs[RV_A0 + (n)])
#define ARCH_SYSCALL_RESULT(f) ((f)->regs[RV_A0])
#define ARCH_CALL_ARG(f, n) ((f)->regs[RV_A0 + (n)])

static inline const uint64_t *arch_syscall_args(const struct exception_frame *f) { return &f->regs[RV_A0]; }
static inline const uint64_t *arch_frame_registers(const struct exception_frame *f) { return f->regs; }
static inline uint64_t arch_frame_pc(const struct exception_frame *f) { return f->sepc; }
/* s0 points just above the saved return address and previous s0. */
static inline uint64_t arch_frame_fp(const struct exception_frame *f) { return f->regs[8]; }
static inline uint64_t arch_frame_link(const struct exception_frame *f) { return f->regs[1]; }
enum { ARCH_FRAME_RECORD_NEXT = -16, ARCH_FRAME_RECORD_RETURN = -8 };
static inline void arch_frame_set_pc(struct exception_frame *f, uint64_t pc) { f->sepc = pc; }
static inline void arch_frame_set_return_address(struct exception_frame *f, uint64_t pc) { f->regs[RV_RA] = pc; }
static inline uint64_t arch_frame_status(const struct exception_frame *f) { return f->sstatus; }
static inline void arch_frame_init_user(struct exception_frame *f, uint64_t pc)
{ *f = (struct exception_frame){.sepc = pc}; } /* SPP clear: return to U-mode */
static inline void arch_frame_keep_user_status(struct exception_frame *f, const struct exception_frame *from)
{ f->sstatus = from->sstatus & ~(uint64_t)RV_SSTATUS_SPP; }
/* sstatus stays the fresh user value: RISC-V keeps no condition flags. */
static inline void arch_frame_restore_user(struct exception_frame *f, const struct exception_frame *saved)
{
    arch_frame_init_user(f, saved->sepc);
    for (unsigned i = 1; i < 32; ++i) { f->regs[i] = saved->regs[i]; }
}
static inline void arch_frame_restart_syscall(struct exception_frame *f) { f->sepc -= 4; } /* ecall is 4 bytes */
static inline bool arch_frame_to_user(const struct exception_frame *f) { return !(f->sstatus & RV_SSTATUS_SPP); }
static inline void arch_frame_return_to_kernel(struct exception_frame *f, uint64_t pc)
{
    f->sepc = pc;
    f->sstatus |= RV_SSTATUS_SPP;
}
static inline enum arch_trap arch_frame_trap(const struct exception_frame *f)
{
    if (f->scause >> RV_SCAUSE_INTERRUPT_SHIFT) { return ARCH_TRAP_IRQ; }
    switch (f->scause) {
        case RV_CAUSE_USER_ECALL: return ARCH_TRAP_SYSCALL;
        case RV_CAUSE_LOAD_PAGE:
        case RV_CAUSE_STORE_PAGE:
        case RV_CAUSE_LOAD_ACCESS:
        case RV_CAUSE_STORE_ACCESS: return ARCH_TRAP_DATA_ABORT;
        case RV_CAUSE_INSTRUCTION_PAGE:
        case RV_CAUSE_INSTRUCTION_ACCESS: return ARCH_TRAP_INSTRUCTION_ABORT;
        case RV_CAUSE_BREAKPOINT: return ARCH_TRAP_BREAKPOINT;
        default: return ARCH_TRAP_FAULT;
    }
}
/* Sv39 page faults do not report a table level; leaf (3) is assumed. */
static inline struct arch_fault arch_frame_fault(const struct exception_frame *f)
{
    bool page =
        f->scause == RV_CAUSE_LOAD_PAGE || f->scause == RV_CAUSE_STORE_PAGE || f->scause == RV_CAUSE_INSTRUCTION_PAGE;
    return (struct arch_fault){
        .address = f->stval,
        .kind = page ? ARCH_FAULT_TRANSLATION : ARCH_FAULT_PERMISSION,
        .level = 3,
        .write = f->scause == RV_CAUSE_STORE_PAGE || f->scause == RV_CAUSE_STORE_ACCESS,
        .address_valid = true};
}
static inline uint64_t arch_frame_syndrome(const struct exception_frame *f) { return f->scause; }
static inline uint64_t arch_frame_fault_address(const struct exception_frame *f) { return f->stval; }
static inline bool arch_syndrome_has_address(uint64_t syndrome)
{ return syndrome == RV_CAUSE_LOAD_PAGE || syndrome == RV_CAUSE_STORE_PAGE || syndrome == RV_CAUSE_INSTRUCTION_PAGE; }
static inline bool arch_syndrome_permission_fault(uint64_t syndrome, bool instruction)
{ return syndrome == (instruction ? RV_CAUSE_INSTRUCTION_ACCESS : RV_CAUSE_STORE_ACCESS); }
/* RV64 has no single-step bit in sstatus; debug uses the trigger module. */
static inline void arch_frame_set_debug(struct exception_frame *f, bool enabled, bool step)
{
    (void)f;
    (void)enabled;
    (void)step;
}
static inline bool arch_frame_stepping(const struct exception_frame *f)
{
    (void)f;
    return false;
}

static inline void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer)
{
    *sp = 0; /* the trap frame holds sp and tp on RV64 */
    *thread_pointer = 0;
}
static inline void arch_user_registers_restore(uint64_t sp, uint64_t thread_pointer)
{
    (void)sp;
    (void)thread_pointer;
}

static inline bool arch_user_page_accessible(uint64_t page, bool write)
{
    (void)page;
    (void)write;
    return false; /* the RV64 layer translates through the page tables */
}
static inline uint64_t arch_user_load64(uint64_t address) { return *(const volatile uint64_t *)(uintptr_t)address; }
static inline void arch_user_store64(uint64_t address, uint64_t word)
{ *(volatile uint64_t *)(uintptr_t)address = word; }
static inline unsigned char arch_user_load8(uint64_t address)
{ return *(const volatile unsigned char *)(uintptr_t)address; }
static inline void arch_user_store8(uint64_t address, unsigned char value)
{ *(volatile unsigned char *)(uintptr_t)address = value; }

static inline uint64_t arch_address_space_current(void) { return 0; }
static inline void arch_task_context_entry(struct task_context *context, uint64_t pc) { context->entry = pc; }

static inline void arch_cpu_relax(void) {}
static inline uint32_t arch_load_acquire32(const uint32_t *word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
static inline bool arch_random64(uint64_t *value)
{
    (void)value;
    return false; /* Zkr's seed CSR is optional */
}
static inline void *arch_cpu_local(void) { return (void *)0; }
#endif
