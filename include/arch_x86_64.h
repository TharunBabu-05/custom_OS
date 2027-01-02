/* x86-64 implementation of the inline architecture interface (arch.h), for
 * the shared core on x86-64 (kernel plan task 558, ADR 0007 stage 4). The
 * frame holds the general registers, vector and error code, the CPU's iret
 * frame, the fault address (CR2) and a return-address field for future
 * shared-core thread entry. Existing x86-64 thread entry prepares the
 * return address on the user stack. System calls use
 * the number in rax, arguments in rdi, rsi, rdx, r10, r8, r9 and the result
 * in rax. Only arch.h includes this header. */
#ifndef OUROS_ARCH_X86_64_H
#define OUROS_ARCH_X86_64_H

#define X86_CONTEXT_RBX 0
#define X86_CONTEXT_RBP 8
#define X86_CONTEXT_R12 16
#define X86_CONTEXT_R13 24
#define X86_CONTEXT_R14 32
#define X86_CONTEXT_R15 40
#define X86_CONTEXT_SP 48
#define X86_CONTEXT_ENTRY 56
#define X86_CPU_USER_RETURN_SP 32
#define X86_TRAP_IP 152
#define X86_TRAP_CS 160

#ifndef __ASSEMBLER__
#define ARCH_PTE_ADDRESS_MASK UINT64_C(0x000ffffffffff000)
#define ARCH_PTE_ADDRESS_SHIFT 0
#define ARCH_PTE_TABLE_BITS UINT64_C(0x27) /* Present, writable, user, accessed */
#define ARCH_PTE_VALID_BIT UINT64_C(1)
#define ARCH_PTE_ACCESSED_BIT (UINT64_C(1) << 5)
#define ARCH_PTE_WRITE_BIT (UINT64_C(1) << 1)
#define ARCH_PTE_READONLY_BITS UINT64_C(0)
#define ARCH_PTE_EXEC_BIT (UINT64_C(1) << 63)
#define ARCH_PTE_EXEC_BITS UINT64_C(0)

static inline uint64_t arch_user_pte_map(uint64_t physical, bool writable, bool executable, bool huge)
{
    const uint64_t user = UINT64_C(1) << 2, dirty = UINT64_C(1) << 6, page_size = UINT64_C(1) << 7;
    return physical | ARCH_PTE_VALID_BIT | user | ARCH_PTE_ACCESSED_BIT | (writable ? ARCH_PTE_WRITE_BIT | dirty : 0) |
        (executable ? 0 : ARCH_PTE_EXEC_BIT) | (huge ? page_size : 0);
}

static inline bool arch_user_pte_is_block(uint64_t entry)
{ return (entry & (ARCH_PTE_VALID_BIT | UINT64_C(0x80))) == (ARCH_PTE_VALID_BIT | UINT64_C(0x80)); }

enum { X86_RFLAGS_IF = 1u << 9, X86_RFLAGS_TF = 1u << 8, X86_USER_CS = 0x23, X86_KERNEL_CS = 0x08 };
enum { X86_PAGE_FAULT = 14, X86_DEBUG = 1, X86_BREAKPOINT = 3, X86_DEVICE_NOT_AVAILABLE = 7, X86_SYSCALL = 0x80 };
enum { X86_PF_PRESENT = 1, X86_PF_WRITE = 2, X86_PF_USER = 4, X86_PF_FETCH = 16 };

/* The shared-core frame: the entry stub saves the system call argument
 * registers first, in argument order, then the rest and the saved fault
 * address, followed by the CPU's iret frame. */
struct exception_frame {
    uint64_t rdi, rsi, rdx, r10, r8, r9;
    uint64_t rax, rcx, rbx, rbp, r11, r12, r13, r14, r15;
    uint64_t cr2, ret_address;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
};

struct task_context {
    uint64_t rbx, rbp, r12, r13, r14, r15, sp; /* the core reads sp and entry */
    uint64_t entry;
#ifdef OUROS_DEBUG_MEMORY
    uint64_t guard_address, guard;
#endif
};
_Static_assert(
    offsetof(struct task_context, rbx) == X86_CONTEXT_RBX && offsetof(struct task_context, rbp) == X86_CONTEXT_RBP &&
        offsetof(struct task_context, r12) == X86_CONTEXT_R12 &&
        offsetof(struct task_context, r13) == X86_CONTEXT_R13 &&
        offsetof(struct task_context, r14) == X86_CONTEXT_R14 &&
        offsetof(struct task_context, r15) == X86_CONTEXT_R15 && offsetof(struct task_context, sp) == X86_CONTEXT_SP &&
        offsetof(struct task_context, entry) == X86_CONTEXT_ENTRY,
    "x86-64 context switch layout");

enum { ARCH_SYSCALL_ARGS = 6, ARCH_FRAME_REGISTERS = 15, ARCH_CORE_ID = 62 };
#define ARCH_USER_ADDRESS_LIMIT (1ULL << 47) /* canonical lower half */
#define ARCH_IRQ_MASKED(flags) (((flags) & X86_RFLAGS_IF) == 0)
#define ARCH_IRQ_MASKED_STATE 0u

#define ARCH_SYSCALL_NUMBER(f) ((f)->rax)
#define ARCH_SYSCALL_ARG(f, n) ((&(f)->rdi)[(n)])
#define ARCH_SYSCALL_RESULT(f) ((f)->rax)
/* Function calls pass the fourth argument in rcx, system calls in r10. */
#define ARCH_CALL_ARG(f, n) (*((n) == 3 ? &(f)->rcx : &(&(f)->rdi)[(n)]))

static inline const uint64_t *arch_syscall_args(const struct exception_frame *f) { return &f->rdi; }
static inline void arch_frame_copy_registers(const struct exception_frame *f, uint64_t *out, size_t capacity)
{
    const uint64_t registers[ARCH_FRAME_REGISTERS] = {f->r15, f->r14, f->r13, f->r12, f->r11, f->r10, f->r9, f->r8,
                                                      f->rbp, f->rdi, f->rsi, f->rdx, f->rcx, f->rbx, f->rax};
    for (size_t i = 0; i < capacity; ++i) { out[i] = i < ARCH_FRAME_REGISTERS ? registers[i] : 0; }
}
static inline uint64_t arch_frame_pc(const struct exception_frame *f) { return f->rip; }
static inline uint64_t arch_frame_fp(const struct exception_frame *f) { return f->rbp; }
/* Return addresses live on the stack: there is no link register. */
static inline uint64_t arch_frame_link(const struct exception_frame *f)
{
    (void)f;
    return 0;
}
enum { ARCH_FRAME_RECORD_NEXT = 0, ARCH_FRAME_RECORD_RETURN = 8 };
static inline void arch_frame_set_pc(struct exception_frame *f, uint64_t pc) { f->rip = pc; }
static inline void arch_frame_set_return_address(struct exception_frame *f, uint64_t pc) { f->ret_address = pc; }
static inline uint64_t arch_frame_status(const struct exception_frame *f) { return f->rflags; }
static inline void arch_frame_init_user(struct exception_frame *f, uint64_t pc)
{ *f = (struct exception_frame){.rip = pc, .cs = X86_USER_CS, .ss = X86_USER_CS - 8, .rflags = X86_RFLAGS_IF}; }
static inline void arch_frame_keep_user_status(struct exception_frame *f, const struct exception_frame *from)
{
    f->rflags = (from->rflags & 0xcd5) | X86_RFLAGS_IF; /* arithmetic flags, interrupts on */
    f->cs = X86_USER_CS;
    f->ss = X86_USER_CS - 8;
}
static inline void arch_frame_restore_user(struct exception_frame *f, const struct exception_frame *saved)
{
    arch_frame_init_user(f, saved->rip);
    f->rdi = saved->rdi;
    f->rsi = saved->rsi;
    f->rdx = saved->rdx;
    f->r10 = saved->r10;
    f->r8 = saved->r8;
    f->r9 = saved->r9;
    f->rax = saved->rax;
    f->rcx = saved->rcx;
    f->rbx = saved->rbx;
    f->rbp = saved->rbp;
    f->r11 = saved->r11;
    f->r12 = saved->r12;
    f->r13 = saved->r13;
    f->r14 = saved->r14;
    f->r15 = saved->r15;
    f->rsp = saved->rsp;
    arch_frame_keep_user_status(f, saved);
}
static inline void arch_frame_restart_syscall(struct exception_frame *f) { f->rip -= 2; } /* int 0x80 / syscall */
static inline bool arch_frame_to_user(const struct exception_frame *f) { return (f->cs & 3) == 3; }
static inline void arch_frame_return_to_kernel(struct exception_frame *f, uint64_t pc)
{
    f->rip = pc;
    f->cs = X86_KERNEL_CS;
    f->ss = X86_KERNEL_CS + 8;
}
static inline enum arch_trap arch_frame_trap(const struct exception_frame *f)
{
    if (f->vector >= 32 && f->vector != X86_SYSCALL) { return ARCH_TRAP_IRQ; }
    switch (f->vector) {
        case X86_SYSCALL: return ARCH_TRAP_SYSCALL;
        case X86_PAGE_FAULT: return f->error & X86_PF_FETCH ? ARCH_TRAP_INSTRUCTION_ABORT : ARCH_TRAP_DATA_ABORT;
        case X86_DEVICE_NOT_AVAILABLE: return ARCH_TRAP_FP;
        case X86_DEBUG: return ARCH_TRAP_STEP;
        case X86_BREAKPOINT: return ARCH_TRAP_BREAKPOINT;
        default: return ARCH_TRAP_FAULT;
    }
}
static inline struct arch_fault arch_frame_fault(const struct exception_frame *f)
{
    return (struct arch_fault){
        .address = f->cr2,
        .kind = f->error & X86_PF_PRESENT ? ARCH_FAULT_PERMISSION : ARCH_FAULT_TRANSLATION,
        .level = 3,
        .write = (f->error & X86_PF_WRITE) != 0,
        .address_valid = f->vector == X86_PAGE_FAULT};
}
static inline uint64_t arch_frame_syndrome(const struct exception_frame *f) { return f->vector << 32 | f->error; }
static inline uint64_t arch_frame_fault_address(const struct exception_frame *f) { return f->cr2; }
static inline bool arch_syndrome_has_address(uint64_t syndrome) { return syndrome >> 32 == X86_PAGE_FAULT; }
static inline bool arch_syndrome_permission_fault(uint64_t syndrome, bool instruction)
{
    return syndrome >> 32 == X86_PAGE_FAULT && (syndrome & X86_PF_PRESENT) &&
        (instruction ? (syndrome & X86_PF_FETCH) != 0 : (syndrome & X86_PF_WRITE) != 0);
}
static inline void arch_frame_set_debug(struct exception_frame *f, bool enabled, bool step)
{ f->rflags = enabled && step ? f->rflags | X86_RFLAGS_TF : f->rflags & ~(uint64_t)X86_RFLAGS_TF; }
static inline bool arch_frame_stepping(const struct exception_frame *f) { return (f->rflags & X86_RFLAGS_TF) != 0; }

static inline void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer)
{
    *sp = 0; /* the trap frame holds rsp; FS base moves with the thread record */
    *thread_pointer = 0;
}
static inline void arch_user_registers_restore(uint64_t sp, uint64_t thread_pointer)
{
    (void)sp;
    (void)thread_pointer;
}

static inline uint64_t arch_address_space_current(void)
{
    uint64_t root;
    __asm__ volatile("mov %%cr3,%0" : "=r"(root));
    return root;
}

static inline bool arch_user_page_accessible(uint64_t page, bool write)
{
    if (page >= ARCH_USER_ADDRESS_LIMIT) { return false; }
    const uint64_t address_mask = UINT64_C(0x000ffffffffff000);
    const uint64_t required = 5u | (write ? 2u : 0u); /* present, user, writable */
    uint64_t table = arch_address_space_current() & address_mask;
    for (unsigned level = 4; level; --level) {
        const uint64_t *entries = (const void *)(uintptr_t)table;
        uint64_t descriptor = entries[(page >> (12 + 9 * (level - 1))) & 511u];
        if ((descriptor & required) != required) { return false; }
        if (level == 1) { return true; }
        if (descriptor & (1u << 7)) { return level < 4; }
        table = descriptor & address_mask;
    }
    return false;
}
static inline uint64_t arch_user_load64(uint64_t address) { return *(const volatile uint64_t *)(uintptr_t)address; }
static inline void arch_user_store64(uint64_t address, uint64_t word)
{ *(volatile uint64_t *)(uintptr_t)address = word; }
static inline unsigned char arch_user_load8(uint64_t address)
{ return *(const volatile unsigned char *)(uintptr_t)address; }
static inline void arch_user_store8(uint64_t address, unsigned char value)
{ *(volatile unsigned char *)(uintptr_t)address = value; }

static inline void arch_task_context_entry(struct task_context *context, uint64_t pc) { context->entry = pc; }

static inline void arch_cpu_relax(void) {}
static inline uint32_t arch_load_acquire32(const uint32_t *word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
static inline bool arch_random64(uint64_t *value)
{
    (void)value;
    return false; /* RDRAND is optional; the layer probes CPUID */
}
static inline void *arch_cpu_local(void) { return (void *)0; }
#endif /* !__ASSEMBLER__ */
#endif
