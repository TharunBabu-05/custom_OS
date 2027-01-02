#ifndef OUROS_X86_PLATFORM_H
#define OUROS_X86_PLATFORM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "arch.h"

enum {
    X86_PAGE = 4096,
    X86_TIMER_VECTOR = 0x40,
    X86_UART_VECTOR = 0x41,
    X86_WORKER_VECTOR = 0x42,
    X86_TLB_VECTOR = 0x43,
    X86_RESCHED_VECTOR = 0x44,
    X86_AP_LIMIT = 16,
    X86_CPU_STATS_MAX = 4
};

_Static_assert(sizeof(struct exception_frame) == 24 * 8, "shared x86 frame size matches assembly");
_Static_assert(offsetof(struct exception_frame, rdi) == 0, "shared syscall arguments start at frame base");
_Static_assert(offsetof(struct exception_frame, cr2) == 15 * 8, "shared fault address offset");
_Static_assert(offsetof(struct exception_frame, vector) == 17 * 8, "shared vector offset");
_Static_assert(offsetof(struct exception_frame, rip) == X86_TRAP_IP, "shared iret RIP offset");
_Static_assert(offsetof(struct exception_frame, cs) == X86_TRAP_CS, "shared iret CS offset");

struct process;

struct cpu_local {
    uint64_t user_rsp;
    uint64_t kernel_rsp;
    uint64_t sched_rsp;
    struct cpu_local *self;
    uint64_t user_return_sp;
    void (*user_exception)(struct exception_frame *);
    struct exception_frame *user_trap;
    uint64_t broker_rsp, broker_fs;
    uint64_t gdt[7];
    _Alignas(16) unsigned char tss[104];
    struct process *volatile active;
    uint32_t lapic_id;
    uint32_t slot;
    uint32_t ap_completed;
    uint64_t ap_result;
    volatile uint64_t tlb_shootdowns;
    volatile uint64_t ticks;
    volatile uint64_t user_ticks;
    volatile bool online;
    bool is_bsp;
};
_Static_assert(offsetof(struct cpu_local, user_rsp) == 0, "user_rsp offset for %gs:0");
_Static_assert(offsetof(struct cpu_local, kernel_rsp) == 8, "kernel_rsp offset for %gs:8");
_Static_assert(offsetof(struct cpu_local, sched_rsp) == 16, "sched_rsp offset for %gs:16");
_Static_assert(offsetof(struct cpu_local, self) == 24, "self offset for %gs:24");
_Static_assert(offsetof(struct cpu_local, user_return_sp) == X86_CPU_USER_RETURN_SP, "shared user return offset");

struct x86_spinlock {
    volatile uint32_t locked;
};

struct x86_lock_guard {
    struct x86_spinlock *lock;
    uint64_t rflags;
};

static inline uint64_t x86_irq_save(void)
{
    uint64_t rflags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags)::"memory");
    return rflags;
}

static inline void x86_irq_restore(uint64_t rflags)
{
    if (rflags & 0x200u) { __asm__ volatile("sti" ::: "memory"); }
}

static inline struct x86_lock_guard x86_lock(struct x86_spinlock *lock)
{
    uint64_t flags = x86_irq_save();
    for (;;) {
        if (!__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
            return (struct x86_lock_guard){.lock = lock, .rflags = flags};
        }
        /* Re-enable caller interrupts while spinning so remote TLB/resched IPIs never stall. */
        if (flags & 0x200u) {
            __asm__ volatile("sti; pause; cli" ::: "memory");
        } else {
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

static inline void x86_unlock(struct x86_lock_guard guard)
{
    __atomic_store_n(&guard.lock->locked, 0, __ATOMIC_RELEASE);
    x86_irq_restore(guard.rflags);
}

static inline struct cpu_local *x86_this_cpu(void)
{
    struct cpu_local *cpu;
    __asm__("mov %%gs:24,%0" : "=r"(cpu));
    return cpu;
}

extern volatile uint32_t x86_ticks;
extern volatile uint32_t x86_aps;
extern volatile uint32_t x86_uart_irqs;
extern uint32_t x86_timer_reload;
extern volatile uint32_t *const x86_lapic;
extern uint64_t x86_pml4[], x86_pdpt[], x86_gdt[];
extern unsigned char x86_stack_top[];
extern unsigned char x86_ap_stacks[], x86_trap_stacks[];
extern unsigned char x86_ap_boot[], x86_ap_end[];
extern void (*const x86_exc_stubs[32])(void);
extern void x86_timer_entry(void), x86_uart_entry(void), x86_worker_ipi(void);
extern void x86_tlb_ipi(void), x86_resched_ipi(void), x86_spurious_entry(void);
extern void x86_syscall_entry(void);
extern _Noreturn void x86_switch_to_frame(const struct exception_frame *frame);
extern _Noreturn void x86_enter_idle(uint64_t sched_rsp);
extern void x86_call_user_frame(const struct exception_frame *frame);
extern void process_arch_return(void);
bool x86_user_exception(struct exception_frame *frame);
bool x86_user_entry_probe(uint64_t code, uint64_t stack);

void x86_wrmsr(uint32_t index, uint64_t value);
void x86_install_tss(uint64_t *gdt, unsigned char *state, uintptr_t stack);
void x86_load_idt(void);
void x86_gate(unsigned vector, void (*handler)(void));
bool x86_wait_u32(const volatile uint32_t *value, uint32_t target, bool at_least, unsigned slices);
void x86_ipi(uint32_t command);
void x86_init_syscall_msrs(void);
void x86_arm_periodic_timer(void);

struct cpu_local *x86_cpu_by_slot(unsigned slot);
unsigned x86_cpu_online_mask(void);
unsigned x86_cpu_count(void);
void x86_cpu_bsp_init(unsigned bsp_lapic);
void x86_init_fpu(void);
void x86_smp_boot_init(unsigned bsp_lapic, uint64_t firmware_cpus);
void x86_verify_tlb_shootdown(void);
void x86_tlb_shootdown(uint64_t cr3, uint64_t va, uint64_t pages);
void x86_tlb_handle_ipi(void);
void x86_smp_enter_user_mode(void);
void x86_resched_cpu(unsigned slot);
void x86_worker_handle_ipi(void);
_Noreturn void x86_cpu_idle(void);
_Noreturn void x86_fault_msg(const char *msg);
void x86_console_print(const char *s);
struct x86_efi_handoff;
bool x86_gop_init(const struct x86_efi_handoff *boot);
void *x86_kheap_alloc(size_t bytes);
bool x86_kheap_free(void *ptr);
void x86_fault(void) __attribute__((noreturn));
#endif
