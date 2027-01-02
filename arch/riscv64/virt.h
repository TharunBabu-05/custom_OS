#ifndef OUR_RV64_VIRT_H
#define OUR_RV64_VIRT_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "arch.h"

enum { RV_HARTS = 4, RV_PAGE = 4096 };
enum { RV_A1 = 11, RV_A2, RV_A3, RV_A4, RV_A5 };
#define RV_UART UINT64_C(0x10000000)
#define RV_PLIC UINT64_C(0x0c000000)
#define RV_USER_CODE UINT64_C(0x40000000)
#define RV_USER_STACK (RV_USER_CODE + RV_PAGE)
#define RV_FIXTURE_TLS UINT64_C(0x5678)
#define RV_FIXTURE_TLS_RETURN UINT64_C(0x1234)
#define RV_KERNEL UINT64_C(0x80200000)
#ifdef OUROS_RV64_SHARED_CORE
#define RV_ARENA UINT64_C(0x80c00000)
#else
#define RV_ARENA UINT64_C(0x80600000)
#endif
#define RV_ARENA_BYTES (32UL * 1024 * 1024)
#define RV_SIP_SOFT (1UL << 1)
#define RV_SIP_TIMER (1UL << 5)
#define RV_SIP_EXTERNAL (1UL << 9)

extern uint64_t rv_kernel_satp;
static inline long rv_sbi_call4(
    unsigned long extension, unsigned long function, unsigned long first, unsigned long second, unsigned long third,
    unsigned long fourth)
{
    register unsigned long a0 __asm__("a0") = first;
    register unsigned long a1 __asm__("a1") = second;
    register unsigned long a2 __asm__("a2") = third;
    register unsigned long a3 __asm__("a3") = fourth;
    register unsigned long a6 __asm__("a6") = function;
    register unsigned long a7 __asm__("a7") = extension;
    __asm__ volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a2), "r"(a3), "r"(a6), "r"(a7) : "memory");
    return (long)a0;
}
static inline long
rv_sbi(unsigned long extension, unsigned long function, unsigned long first, unsigned long second, unsigned long third)
{ return rv_sbi_call4(extension, function, first, second, third, 0); }
static inline unsigned rv_hart(void)
{
    uintptr_t hart;
    __asm__ volatile("mv %0,tp" : "=r"(hart));
    return (unsigned)hart;
}
static inline uint64_t rv_time(void)
{
    uint64_t now;
    __asm__ volatile("rdtime %0" : "=r"(now));
    return now;
}
static inline void rv_satp(uint64_t root)
{ __asm__ volatile("csrw satp,%0; sfence.vma; fence.i" ::"r"(root) : "memory"); }
void rv_init_hart(unsigned long interrupts);
void rv_print(const char *);
uint64_t rv_utc_seconds(void);
void rv_write(const char *, size_t);
bool rv_console_poll(unsigned char *);
_Noreturn void rv_fail(const char *);
void rv_plic_uart_init(unsigned hart);
void rv_plic_irq(unsigned hart);
bool rv_uart_input(unsigned char *);
void rv_smp_run(unsigned boot);
bool rv_smp_ensure_worker(unsigned boot);
bool rv_smp_ensure_hart(unsigned boot, unsigned hart);
bool rv_smp_start_hart(unsigned hart, void (*fn)(void *), void *arg);
void rv_smp_join_hart(unsigned hart);
bool rv_smp_worker_start(void (*fn)(void *), void *arg);
void rv_smp_worker_join(void);
void rv_smp_worker_kick(void);
unsigned rv_smp_worker_hart(void);
void rv_smp_register_hart(void);
unsigned rv_smp_peer_mask(void);
void rv_ipi(unsigned hart);
void rv_user_init(const uint64_t *kernel_root);
extern unsigned char process_arch_return[];
struct memory_range;
struct platform_boot;
#ifdef OUROS_RV64_SHARED_CORE
void rv_shared_boot(const struct platform_boot *, const struct memory_range *);
unsigned rv_shared_timer_interrupt(void);
bool rv_shared_user_trap(struct exception_frame *);
void rv_smp_send_ipi(unsigned hart);
#else
void rv_runtime_boot(const uint64_t *kernel_root, const struct platform_boot *, const struct memory_range *arena);
bool rv_runtime_active(void);
unsigned rv_runtime_trap(struct exception_frame *frame);
#endif
struct platform_ops;
extern const struct platform_ops rv_platform_ops;
void rv_user_run(unsigned slot);
bool rv_user_check(void);
void rv_user_tlb_check(unsigned boot);
unsigned rv_user_trap(struct exception_frame *frame);
bool rv_plic_net_enable(unsigned hart, unsigned irq);
void rv_plic_net_disable(unsigned hart, unsigned irq);
bool rv_net_start(void);
void rv_net_poll(void);
unsigned rv_net_interrupts(void);
uint64_t rv_net_deadline(void);
void rv_wait_irq(uint64_t deadline);
bool rv_net_irq(unsigned source);
bool rv_net_stop(void);
#endif
