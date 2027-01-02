/* Stub implementation of the architecture interface (see arch.h) for host
 * builds: native host tests and scripts/check-arch-interface.py. The field
 * names deliberately differ from every real architecture, so shared code
 * that reaches into a frame instead of using the interface does not
 * compile. Only arch.h includes this header. */
#ifndef OUROS_ARCH_STUB_H
#define OUROS_ARCH_STUB_H

/* Deliberately use a different layout from any hardware variant. */
#define ARCH_PTE_ADDRESS_MASK UINT64_C(0x0000fffffffff000)
#define ARCH_PTE_ADDRESS_SHIFT 0
#define ARCH_PTE_VALID_BIT (UINT64_C(1) << 4)
#define ARCH_PTE_TABLE_BITS (ARCH_PTE_VALID_BIT | (UINT64_C(1) << 5))
#define ARCH_PTE_ACCESSED_BIT (UINT64_C(1) << 6)
#define ARCH_PTE_WRITE_BIT (UINT64_C(1) << 7)
#define ARCH_PTE_READONLY_BITS UINT64_C(0)
#define ARCH_PTE_EXEC_BIT (UINT64_C(1) << 8)
#define ARCH_PTE_EXEC_BITS ARCH_PTE_EXEC_BIT

static inline uint64_t arch_user_pte_map(uint64_t physical, bool writable, bool executable, bool huge)
{
    return physical | ARCH_PTE_VALID_BIT | ARCH_PTE_ACCESSED_BIT | (writable ? ARCH_PTE_WRITE_BIT : 0) |
        (executable ? ARCH_PTE_EXEC_BIT : 0) | (huge ? UINT64_C(1) << 9 : 0);
}

static inline bool arch_user_pte_is_block(uint64_t entry)
{ return (entry & ARCH_PTE_VALID_BIT) && (entry & (UINT64_C(1) << 9)); }

struct exception_frame {
    uint64_t gpr[32];
    uint64_t pc, status, cause, fault_address;
    enum arch_trap trap;
};

struct task_context {
    uint64_t saved[14], entry, sp;
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};

enum { ARCH_SYSCALL_ARGS = 8, ARCH_FRAME_REGISTERS = 31, ARCH_CORE_ID = 0, ARCH_STUB_USER_STATUS = 1 };
#define ARCH_USER_ADDRESS_LIMIT (1ULL << 39)
#define ARCH_IRQ_MASKED(flags) (((flags) & 1) != 0)
#define ARCH_IRQ_MASKED_STATE 1u

/* Arguments live in gpr[0..7] and the call number in gpr[16]. */
#define ARCH_SYSCALL_NUMBER(f) ((f)->gpr[16])
#define ARCH_SYSCALL_ARG(f, n) ((f)->gpr[(n)])
#define ARCH_SYSCALL_RESULT(f) ((f)->gpr[0])
#define ARCH_CALL_ARG(f, n) ((f)->gpr[(n)])

static inline const uint64_t *arch_syscall_args(const struct exception_frame *f) { return f->gpr; }
static inline const uint64_t *arch_frame_registers(const struct exception_frame *f) { return f->gpr; }
static inline uint64_t arch_frame_pc(const struct exception_frame *f) { return f->pc; }
static inline uint64_t arch_frame_fp(const struct exception_frame *f) { return f->gpr[29]; }
static inline uint64_t arch_frame_link(const struct exception_frame *f) { return f->gpr[30]; }
enum { ARCH_FRAME_RECORD_NEXT = 0, ARCH_FRAME_RECORD_RETURN = 8 };
static inline void arch_frame_set_pc(struct exception_frame *f, uint64_t pc) { f->pc = pc; }
static inline void arch_frame_set_return_address(struct exception_frame *f, uint64_t pc) { f->gpr[31] = pc; }
static inline uint64_t arch_frame_status(const struct exception_frame *f) { return f->status; }
static inline void arch_frame_init_user(struct exception_frame *f, uint64_t pc)
{ *f = (struct exception_frame){.pc = pc, .status = ARCH_STUB_USER_STATUS, .trap = ARCH_TRAP_OTHER}; }
static inline void arch_frame_keep_user_status(struct exception_frame *f, const struct exception_frame *from)
{ f->status = (from->status & ~(uint64_t)ARCH_STUB_USER_STATUS) | ARCH_STUB_USER_STATUS; }
static inline void arch_frame_restore_user(struct exception_frame *f, const struct exception_frame *saved)
{
    arch_frame_init_user(f, saved->pc);
    for (unsigned i = 0; i < 32; ++i) { f->gpr[i] = saved->gpr[i]; }
    arch_frame_keep_user_status(f, saved);
}
static inline void arch_frame_restart_syscall(struct exception_frame *f) { f->pc -= 4; }
static inline bool arch_frame_to_user(const struct exception_frame *f) { return (f->status & 1) != 0; }
static inline void arch_frame_return_to_kernel(struct exception_frame *f, uint64_t pc)
{
    f->pc = pc;
    f->status = 0;
}
static inline enum arch_trap arch_frame_trap(const struct exception_frame *f) { return f->trap; }
static inline struct arch_fault arch_frame_fault(const struct exception_frame *f)
{ return (struct arch_fault){.address = f->fault_address, .address_valid = true}; }
static inline uint64_t arch_frame_syndrome(const struct exception_frame *f) { return f->cause; }
static inline uint64_t arch_frame_fault_address(const struct exception_frame *f) { return f->fault_address; }
static inline bool arch_syndrome_has_address(uint64_t syndrome) { return syndrome != 0; }
static inline bool arch_syndrome_permission_fault(uint64_t syndrome, bool instruction)
{ return syndrome == (instruction ? 2u : 1u); }
static inline void arch_frame_set_debug(struct exception_frame *f, bool enabled, bool step)
{ f->status = (f->status & 1) | (enabled ? 2u : 0) | (step ? 4u : 0); }
static inline bool arch_frame_stepping(const struct exception_frame *f) { return (f->status & 4) != 0; }

static inline void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer)
{
    *sp = 0;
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
    return false;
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
    return false;
}
static inline void *arch_cpu_local(void) { return (void *)0; }
#endif
