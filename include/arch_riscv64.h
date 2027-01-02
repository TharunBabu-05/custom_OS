/* RV64 implementation of the inline architecture interface (arch.h), for the
 * shared core on RISC-V (kernel plan task 557, ADR 0007 stage 3). The frame
 * is the trap frame the RV64 entry code saves: x0..x31 as regs[], then the
 * supervisor CSRs. System calls use ecall with the number in a7, arguments
 * in a0..a5 and the result in a0. The supervisor vector also includes
 * the frame offsets; C code uses arch.h. */
#ifndef OUROS_ARCH_RISCV64_H
#define OUROS_ARCH_RISCV64_H

#define RV_FRAME_PC 256
#define RV_FRAME_STATUS 264
#define RV_FRAME_CAUSE 272
#define RV_FRAME_VALUE 280
#define RV_FRAME_PTE 288
#define RV_FRAME_LEVEL 296
#define RV_FRAME_BYTES 304
#define RV_SSTATUS_FS_INITIAL 0x2000
#define RV_SSTATUS_FS_MASK 0x6000
#define RV_FP_FCSR 512

#ifndef __ASSEMBLER__
#include "mmu.h"

#define RV_SATP_SV39 (UINT64_C(8) << 60)
#define RV_SATP_PPN_MASK ((UINT64_C(1) << 44) - 1)

/* Sv39 stores a 44-bit physical page number in bits 10-53. */
#define ARCH_PTE_ADDRESS_MASK UINT64_C(0x003ffffffffffc00)
#define ARCH_PTE_ADDRESS_SHIFT 2
#define ARCH_PTE_TABLE_BITS UINT64_C(1)
#define ARCH_PTE_VALID_BIT UINT64_C(1)
#define ARCH_PTE_ACCESSED_BIT (UINT64_C(1) << 6)
#define ARCH_PTE_WRITE_BIT (UINT64_C(1) << 2)
#define ARCH_PTE_READONLY_BITS UINT64_C(0)
#define ARCH_PTE_EXEC_BIT (UINT64_C(1) << 3)
#define ARCH_PTE_EXEC_BITS ARCH_PTE_EXEC_BIT

static inline uint64_t arch_user_pte_map(uint64_t physical, bool writable, bool executable, bool huge)
{
    (void)huge; /* A leaf at the middle level is a superpage. */
    const uint64_t readable = UINT64_C(1) << 1, user = UINT64_C(1) << 4, dirty = UINT64_C(1) << 7;
    return (physical >> ARCH_PTE_ADDRESS_SHIFT) | ARCH_PTE_VALID_BIT | readable | user | ARCH_PTE_ACCESSED_BIT |
        (writable ? ARCH_PTE_WRITE_BIT | dirty : 0) | (executable ? ARCH_PTE_EXEC_BIT : 0);
}

static inline bool arch_user_pte_is_block(uint64_t entry)
{ return (entry & ARCH_PTE_VALID_BIT) && (entry & UINT64_C(0x0e)); }

enum { RV_RA = 1, RV_SP = 2, RV_TP = 4, RV_A0 = 10, RV_A7 = 17 };
enum { RV_ARCH_SSTATUS_SPP = 1u << 8, RV_SCAUSE_INTERRUPT_SHIFT = 63 };
enum {
    RV_CAUSE_INSTRUCTION_MISALIGNED = 0,
    RV_CAUSE_INSTRUCTION_ACCESS = 1,
    RV_CAUSE_ILLEGAL = 2,
    RV_ARCH_CAUSE_BREAKPOINT = 3,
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
    union {
        uint64_t fault_pte;
        uint64_t fault_instruction;
    };
    uint64_t fault_level;
};
_Static_assert(offsetof(struct exception_frame, sepc) == RV_FRAME_PC, "RV64 frame PC");
_Static_assert(offsetof(struct exception_frame, sstatus) == RV_FRAME_STATUS, "RV64 frame status");
_Static_assert(offsetof(struct exception_frame, scause) == RV_FRAME_CAUSE, "RV64 frame cause");
_Static_assert(offsetof(struct exception_frame, stval) == RV_FRAME_VALUE, "RV64 frame value");
_Static_assert(offsetof(struct exception_frame, fault_pte) == RV_FRAME_PTE, "RV64 frame fault PTE");
_Static_assert(offsetof(struct exception_frame, fault_level) == RV_FRAME_LEVEL, "RV64 frame fault level");
_Static_assert(sizeof(struct exception_frame) == RV_FRAME_BYTES, "RV64 frame size");

struct task_context {
    uint64_t ra, sp, s[12];
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};
_Static_assert(
    offsetof(struct task_context, ra) == 0 && offsetof(struct task_context, sp) == 8 &&
        offsetof(struct task_context, s) == 16,
    "RV64 context switch layout");

enum { ARCH_SYSCALL_ARGS = 6, ARCH_FRAME_REGISTERS = 32, ARCH_CORE_ID = 243 };
#define ARCH_USER_ADDRESS_LIMIT (1ULL << 38) /* Sv39 lower half */
#define ARCH_IRQ_MASKED(flags) (((flags) & 2) == 0) /* sstatus.SIE clear */
#define ARCH_IRQ_MASKED_STATE 0u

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
{ f->sstatus = from->sstatus & ~(uint64_t)RV_ARCH_SSTATUS_SPP; }
/* sstatus stays the fresh user value: RISC-V keeps no condition flags. */
static inline void arch_frame_restore_user(struct exception_frame *f, const struct exception_frame *saved)
{
    arch_frame_init_user(f, saved->sepc);
    for (unsigned i = 1; i < 32; ++i) { f->regs[i] = saved->regs[i]; }
}
static inline void arch_frame_restart_syscall(struct exception_frame *f) { f->sepc -= 4; } /* ecall is 4 bytes */
static inline bool arch_frame_to_user(const struct exception_frame *f) { return !(f->sstatus & RV_ARCH_SSTATUS_SPP); }
static inline void arch_frame_return_to_kernel(struct exception_frame *f, uint64_t pc)
{
    f->sepc = pc;
    f->sstatus |= RV_ARCH_SSTATUS_SPP;
}

static inline bool rv_fp_instruction(uint64_t bits)
{
    if ((bits & 3) != 3) {
        /* RV64GC compressed FLD and FSD with a register or SP base. */
        unsigned quadrant = (unsigned)bits & 3, operation = ((unsigned)bits >> 13) & 7;
        return (quadrant == 0 || quadrant == 2) && (operation == 1 || operation == 5);
    }
    unsigned opcode = (unsigned)bits & 0x7f, funct3 = ((unsigned)bits >> 12) & 7;
    switch (opcode) {
        case 0x07:
        case 0x27: return funct3 == 2 || funct3 == 3; /* FLW, FLD, FSW, FSD */
        case 0x43:
        case 0x47:
        case 0x4b:
        case 0x4f:
        case 0x53: return true;
        case 0x73: {
            unsigned csr = ((unsigned)bits >> 20) & 0xfff;
            return funct3 && funct3 != 4 && csr >= 1 && csr <= 3; /* fflags, frm, fcsr */
        }
        default: return false;
    }
}

static inline enum arch_trap arch_frame_trap(const struct exception_frame *f)
{
    if (f->scause >> RV_SCAUSE_INTERRUPT_SHIFT) { return ARCH_TRAP_IRQ; }
    switch (f->scause) {
        case RV_CAUSE_USER_ECALL: return ARCH_TRAP_SYSCALL;
        case RV_CAUSE_ILLEGAL:
            return !(f->sstatus & RV_SSTATUS_FS_MASK) && rv_fp_instruction(f->fault_instruction) ? ARCH_TRAP_FP
                                                                                                 : ARCH_TRAP_FAULT;
        case RV_CAUSE_LOAD_PAGE:
        case RV_CAUSE_STORE_PAGE:
        case RV_CAUSE_LOAD_ACCESS:
        case RV_CAUSE_STORE_ACCESS: return ARCH_TRAP_DATA_ABORT;
        case RV_CAUSE_INSTRUCTION_PAGE:
        case RV_CAUSE_INSTRUCTION_ACCESS: return ARCH_TRAP_INSTRUCTION_ABORT;
        case RV_ARCH_CAUSE_BREAKPOINT: return ARCH_TRAP_BREAKPOINT;
        default: return ARCH_TRAP_FAULT;
    }
}
static inline bool rv_page_fault(uint64_t cause)
{ return cause == RV_CAUSE_LOAD_PAGE || cause == RV_CAUSE_STORE_PAGE || cause == RV_CAUSE_INSTRUCTION_PAGE; }

static inline struct arch_fault arch_frame_fault(const struct exception_frame *f)
{
    bool page = rv_page_fault(f->scause);
    bool access = f->scause == RV_CAUSE_LOAD_ACCESS || f->scause == RV_CAUSE_STORE_ACCESS ||
        f->scause == RV_CAUSE_INSTRUCTION_ACCESS;
    bool write = f->scause == RV_CAUSE_STORE_PAGE || f->scause == RV_CAUSE_STORE_ACCESS;
    enum arch_fault_kind kind = ARCH_FAULT_OTHER;
    if (page) {
        uint64_t need = UINT64_C(0x10) | (write ? 4u : (f->scause == RV_CAUSE_INSTRUCTION_PAGE ? 8u : 2u));
        uint64_t accessed = write ? UINT64_C(0xc0) : UINT64_C(0x40);
        if (!(f->fault_pte & 1)) {
            kind = ARCH_FAULT_TRANSLATION;
        } else if ((f->fault_pte & need) == need && (f->fault_pte & accessed) != accessed) {
            kind = ARCH_FAULT_ACCESS_FLAG;
        } else {
            kind = ARCH_FAULT_PERMISSION;
        }
    }
    return (struct arch_fault){
        .address = f->stval,
        .kind = kind,
        .level = (unsigned)f->fault_level,
        .write = write,
        .address_valid = page || access,
        .external = access};
}
static inline uint64_t arch_frame_syndrome(const struct exception_frame *f) { return f->scause; }
static inline uint64_t arch_frame_fault_address(const struct exception_frame *f) { return f->stval; }
static inline bool arch_syndrome_has_address(uint64_t syndrome) { return rv_page_fault(syndrome); }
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

void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer);
void arch_user_registers_restore(uint64_t sp, uint64_t thread_pointer);

static inline uint64_t rv_read_satp(void)
{
    uint64_t root;
    __asm__ volatile("csrr %0,satp" : "=r"(root));
    return root;
}

static inline uint64_t arch_address_space_current(void)
{
    uint64_t satp = rv_read_satp();
    return (satp >> 60) == 8 ? mmu_tagged_root((satp & RV_SATP_PPN_MASK) << 12, (uint16_t)(satp >> 44)) : 0;
}

/* The RV64 kernel identity maps its page tables. Walk the active Sv39
 * root with the same leaf permission requirements as a user data access.
 * The caller holds the address space stable until the copy finishes. */
static inline uint64_t rv_active_leaf(uint64_t page, uint64_t *fault_level)
{
    uint64_t satp = rv_read_satp();
    *fault_level = 1;
    if (satp >> 60 != 8 || page >= ARCH_USER_ADDRESS_LIMIT) { return 0; }
    const volatile uint64_t *table = (const volatile uint64_t *)(uintptr_t)((satp & RV_SATP_PPN_MASK) << 12);
    for (int level = 2; level >= 0; --level) {
        *fault_level = 3 - (unsigned)level;
        uint64_t pte = table[(page >> (12 + level * 9)) & 511];
        if (!(pte & 1) || (pte >> 54) || ((pte & 4) && !(pte & 2))) { return 0; }
        uint64_t ppn = (pte >> 10) & RV_SATP_PPN_MASK;
        if (pte & 14) {
            uint64_t low = (1ULL << (level * 9)) - 1;
            return ppn & low ? 0 : pte;
        }
        if (!level || !ppn || (pte & 0xd0)) { return 0; } /* nonleaf U/A/D must be clear */
        table = (const volatile uint64_t *)(uintptr_t)(ppn << 12);
    }
    return 0;
}

static inline bool arch_user_page_accessible(uint64_t page, bool write)
{
    uint64_t level;
    unsigned required = write ? 0x16 : 0x12; /* U, R and optionally W */
    return (rv_active_leaf(page, &level) & required) == required;
}

/* A checked caller uses SUM for precisely one load/store. Restore its
 * previous value as well as its interrupt state before leaving the copy. */
static inline uint64_t arch_user_access_begin(void)
{
    uint64_t status, sum = 1ULL << 18;
    __asm__ volatile("csrrci %0,sstatus,2; csrs sstatus,%1" : "=&r"(status) : "r"(sum) : "memory");
    return status;
}
static inline void arch_user_access_end(uint64_t status)
{
    uint64_t sum = 1ULL << 18;
    if (!(status & sum)) { __asm__ volatile("csrc sstatus,%0" ::"r"(sum) : "memory"); }
    if (!ARCH_IRQ_MASKED(status)) { __asm__ volatile("csrsi sstatus,2" ::: "memory"); }
}
static inline uint64_t arch_user_load64(uint64_t address)
{
    uint64_t status = arch_user_access_begin(), word;
    __asm__ volatile("ld %0,0(%1)" : "=r"(word) : "r"(address) : "memory");
    arch_user_access_end(status);
    return word;
}
static inline void arch_user_store64(uint64_t address, uint64_t word)
{
    uint64_t status = arch_user_access_begin();
    __asm__ volatile("sd %0,0(%1)" ::"r"(word), "r"(address) : "memory");
    arch_user_access_end(status);
}
static inline unsigned char arch_user_load8(uint64_t address)
{
    uint64_t status = arch_user_access_begin();
    unsigned char byte;
    __asm__ volatile("lbu %0,0(%1)" : "=r"(byte) : "r"(address) : "memory");
    arch_user_access_end(status);
    return byte;
}
static inline void arch_user_store8(uint64_t address, unsigned char value)
{
    uint64_t status = arch_user_access_begin();
    __asm__ volatile("sb %0,0(%1)" ::"r"(value), "r"(address) : "memory");
    arch_user_access_end(status);
}
static inline void arch_task_context_entry(struct task_context *context, uint64_t pc) { context->ra = pc; }

static inline void arch_cpu_relax(void) {}
static inline uint32_t arch_load_acquire32(const uint32_t *word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
static inline bool arch_random64(uint64_t *value)
{
    (void)value;
    return false; /* Zkr's seed CSR is optional */
}
#ifdef OUROS_RV64_SHARED_CORE
void *arch_cpu_local(void);
#else
static inline void *arch_cpu_local(void) { return (void *)0; }
#endif
#endif /* __ASSEMBLER__ */
#endif
