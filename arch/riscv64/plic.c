#include "virt.h"

enum { UART_IRQ = 10, RX_CAPACITY = 64 };
static unsigned char rx[RX_CAPACITY];
static unsigned head, tail;
static bool input_error;
static volatile uint8_t *const uart = (void *)RV_UART;

static volatile uint32_t *reg(unsigned offset) { return (volatile uint32_t *)(uintptr_t)(RV_PLIC + offset); }

static unsigned context(unsigned hart) { return 2 * hart + 1; } /* QEMU virt exposes M and S contexts in hart order. */

void rv_plic_uart_init(unsigned hart)
{
    unsigned ctx = context(hart);
    uart[1] = 0;
    /* Interrupt at 14 waiting bytes or after a short pause. With a 1-byte
     * trigger QEMU refuses input while one byte waits, and its Windows
     * stdio console drops what the UART refuses. */
    uart[2] = 0xc7;
    *reg(4 * UART_IRQ) = 1;
    *reg(0x2000 + 0x80 * ctx) = 1u << UART_IRQ;
    *reg(0x200000 + 0x1000 * ctx) = 0;
    __asm__ volatile("fence iorw,iorw" ::: "memory");
    uart[1] = 1;
}

bool rv_plic_net_enable(unsigned hart, unsigned irq)
{
    if (!irq || irq > 8) { return false; }
    *reg(4 * irq) = 1;
    unsigned control = 0x2000 + 0x80 * context(hart);
    *reg(control) |= 1u << irq;
    __asm__ volatile("fence iorw,iorw" ::: "memory");
    return true;
}
void rv_plic_net_disable(unsigned hart, unsigned irq)
{
    if (irq && irq <= 8) {
        *reg(0x2000 + 0x80 * context(hart)) &= ~(1u << irq);
        __asm__ volatile("fence iorw,iorw" ::: "memory");
    }
}
void rv_plic_irq(unsigned hart)
{
    volatile uint32_t *claim = reg(0x200004 + 0x1000 * context(hart));
    uint32_t id = *claim;
    if (!id) { return; }
    if (id != UART_IRQ) {
        bool handled = rv_net_irq(id);
        __asm__ volatile("fence iorw,iorw" ::: "memory");
        *claim = id;
        if (!handled) { rv_fail("unexpected PLIC source"); }
        return;
    }
    for (unsigned i = 0; i < RX_CAPACITY; ++i) {
        unsigned status = uart[5];
        if (status & 0x1e) { __atomic_store_n(&input_error, true, __ATOMIC_RELAXED); }
        if (!(status & 1)) { break; }
        unsigned char byte = uart[0];
        unsigned next = (head + 1) % RX_CAPACITY;
        if (next == __atomic_load_n(&tail, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&input_error, true, __ATOMIC_RELAXED);
            continue;
        }
        rx[head] = byte;
        __atomic_store_n(&head, next, __ATOMIC_RELEASE);
    }
    __asm__ volatile("fence iorw,iorw" ::: "memory");
    *claim = id;
}

bool rv_uart_input(unsigned char *byte)
{
    if (__atomic_load_n(&input_error, __ATOMIC_RELAXED)) { rv_fail("UART receive error or overflow"); }
    if (tail == __atomic_load_n(&head, __ATOMIC_ACQUIRE)) { return false; }
    *byte = rx[tail];
    __atomic_store_n(&tail, (tail + 1) % RX_CAPACITY, __ATOMIC_RELEASE);
    return true;
}
