/* Arm PL011 DDI0183: offsets and bits, 32-bit accesses.
 * The caller supplies the CPU physical base and UART input clock. */
#include "console.h"
#include "cpu.h"
#include "irq.h"
enum {
    DR = 0x00,
    ECR = 0x04,
    FR = 0x18,
    IBRD = 0x24,
    FBRD = 0x28,
    LCRH = 0x2c,
    CR = 0x30,
    IMSC = 0x38,
    RIS = 0x3c,
    ICR = 0x44
};
enum {
    RX_EMPTY = 1u << 4,
    FIFO_ENABLE = 1u << 4,
    FRAME_ERROR = 1u << 8,
    PARITY_ERROR = 1u << 9,
    BREAK_ERROR = 1u << 10,
    OVERRUN_ERROR = 1u << 11,
    RX_ERRORS = 0xf00
};
enum { RX_IRQ_MASK = (1u << 4) | (1u << 6) | (RX_ERRORS >> 1), RX_QUEUE = 1024, RX_DRAIN_BUDGET = 64 };
static uintptr_t uart_base;
static struct uart_rx_status rx;
static unsigned char pending[RX_QUEUE];
static unsigned head, tail;
/* One interrupt producer and one boot CPU consumer. A loss freezes head
 * until the consumer discards the old queue and acknowledges the gap. */
static uint64_t loss_sequence, loss_seen;
static bool paused;
static void increment(uint64_t *value)
{
    /* A single producer owns these counters in each routing mode. */
    __atomic_store_n(value, __atomic_load_n(value, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}
static uint32_t read_reg(unsigned offset)
{
    uint32_t value = *(volatile uint32_t *)(uart_base + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return value;
}
static void write_reg(unsigned offset, uint32_t value)
{
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint32_t *)(uart_base + offset) = value;
}
bool uart_init(uintptr_t base, uint32_t clock, uint32_t baud)
{
    if (!base || !baud) { return false; }
    uint64_t divisor = ((uint64_t)clock * 4 + baud / 2) / baud;
    if (divisor < 64 || divisor / 64 > 65535) { return false; }
    uart_base = base;
    write_reg(CR, 0);
    while (read_reg(FR) & (1u << 3)) {}
    write_reg(IMSC, 0);
    write_reg(ICR, 0x7ff);
    write_reg(IBRD, (uint32_t)(divisor / 64));
    write_reg(FBRD, (uint32_t)(divisor % 64));
    write_reg(LCRH, (3u << 5) | (1u << 4)); /* 8N1, FIFO enabled */
    write_reg(CR, (1u << 9) | (1u << 8) | 1u); /* RX, TX, UART enable */
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
bool uart_attach_firmware(uintptr_t base)
{
    if (!base || (base & 3)) { return false; }
    uart_base = base;
    uint32_t control = read_reg(CR);
    /* Pi 5 firmware configures UART10 clocks, pins and 115200 baud. Preserve
     * that setup instead of assuming its source clock equals QEMU's 24 MHz. */
    if ((control & ((1u << 8) | 1u)) != ((1u << 8) | 1u)) { return false; }
    write_reg(IMSC, 0);
    write_reg(ICR, 0x7ff);
    write_reg(CR, control | (1u << 9));
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
void uart_putc(char c)
{
    while (read_reg(FR) & (1u << 5)) {}
    write_reg(DR, (unsigned char)c);
}
void uart_drain(void)
{
    uint64_t start = timer_ticks(), limit = timer_frequency() / 20;
    while ((read_reg(FR) & (1u << 3)) && timer_ticks() - start < limit) {}
}
static int receive_error(uint32_t errors)
{
    if (errors & FRAME_ERROR) { increment(&rx.framing); }
    if (errors & PARITY_ERROR) { increment(&rx.parity); }
    if (errors & BREAK_ERROR) { increment(&rx.breaks); }
    if (errors & OVERRUN_ERROR) { increment(&rx.overruns); }
    if (errors & OVERRUN_ERROR) {
        /* Queued bytes can predate the lost byte, including a line ending. */
        for (unsigned i = 0; i < 32 && !(read_reg(FR) & RX_EMPTY); ++i) { (void)read_reg(DR); }
    }
    write_reg(ECR, 0);
    write_reg(ICR, errors >> 1);
    return CONSOLE_RX_ERROR;
}
static int hardware_getc(void)
{
    /* Detect a full-FIFO overrun before returning any earlier queued byte. */
    if (read_reg(RIS) & (OVERRUN_ERROR >> 1)) { return receive_error(OVERRUN_ERROR); }
    if (read_reg(FR) & RX_EMPTY) { return CONSOLE_NO_INPUT; }
    uint32_t data = read_reg(DR);
    if (data & RX_ERRORS) { return receive_error(data & RX_ERRORS); }
    increment(&rx.bytes);
    return (int)(data & 0xff);
}
static void queue_receive(bool worker)
{
    unsigned at = __atomic_load_n(&head, __ATOMIC_RELAXED);
    uint64_t loss = __atomic_load_n(&loss_sequence, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < RX_DRAIN_BUDGET; ++i) {
        int c = hardware_getc();
        if (c == CONSOLE_NO_INPUT) { return; }
        if (loss != __atomic_load_n(&loss_seen, __ATOMIC_ACQUIRE)) {
            if (c >= 0) { increment(&rx.discarded); }
            continue;
        }
        unsigned after = (at + 1) % RX_QUEUE;
        bool full = after == __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
        if (full || c == CONSOLE_RX_ERROR) {
            if (full) { increment(&rx.queue_overflows); }
            if (c >= 0) { increment(&rx.discarded); }
            __atomic_store_n(&loss_sequence, ++loss, __ATOMIC_RELEASE);
            continue;
        }
        pending[at] = (unsigned char)c;
        at = after;
        __atomic_store_n(&head, at, __ATOMIC_RELEASE);
    }
    /* Only the local IRQ mode can hand the FIFO back to the boot CPU. A
     * remote producer leaves any remaining level pending for its next IRQ. */
    if (!worker) {
        write_reg(IMSC, 0);
        paused = true;
    }
}
void uart_rx_interrupt_enable(bool enabled)
{
    rx.interrupt_mode = enabled;
    paused = false;
    write_reg(IMSC, enabled ? RX_IRQ_MASK : 0);
    __asm__ volatile("dsb sy" ::: "memory");
}
void uart_rx_interrupt_mask(void)
{
    write_reg(IMSC, 0);
    __asm__ volatile("dsb sy" ::: "memory");
}
void uart_rx_interrupt(bool worker)
{
    increment(&rx.interrupts);
    if (worker) { increment(&rx.worker_interrupts); }
    queue_receive(worker);
}
int uart_getc(void)
{
    if (!rx.interrupt_mode && __atomic_load_n(&head, __ATOMIC_RELAXED) == __atomic_load_n(&tail, __ATOMIC_RELAXED) &&
        __atomic_load_n(&loss_sequence, __ATOMIC_RELAXED) == __atomic_load_n(&loss_seen, __ATOMIC_RELAXED)) {
        return hardware_getc();
    }
    uint64_t flags = irq_save();
    unsigned at = __atomic_load_n(&tail, __ATOMIC_RELAXED);
    if (paused && __atomic_load_n(&head, __ATOMIC_ACQUIRE) == at) {
        paused = false;
        queue_receive(false);
        if (!paused) { write_reg(IMSC, RX_IRQ_MASK); }
    }
    int result = CONSOLE_NO_INPUT;
    uint64_t loss = __atomic_load_n(&loss_sequence, __ATOMIC_ACQUIRE);
    unsigned end = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    if (loss != __atomic_load_n(&loss_seen, __ATOMIC_RELAXED)) {
        __atomic_store_n(&tail, end, __ATOMIC_RELEASE);
        __atomic_store_n(&loss_seen, loss, __ATOMIC_RELEASE);
        result = CONSOLE_RX_ERROR;
    } else if (end != at) {
        result = pending[at];
        __atomic_store_n(&tail, (at + 1) % RX_QUEUE, __ATOMIC_RELEASE);
    } else if (!rx.interrupt_mode) {
        result = hardware_getc();
    }
    irq_restore(flags);
    return result;
}
struct uart_rx_status uart_rx_status(void)
{
    uint64_t flags = irq_save();
    struct uart_rx_status status = {
        .bytes = __atomic_load_n(&rx.bytes, __ATOMIC_RELAXED),
        .framing = __atomic_load_n(&rx.framing, __ATOMIC_RELAXED),
        .parity = __atomic_load_n(&rx.parity, __ATOMIC_RELAXED),
        .breaks = __atomic_load_n(&rx.breaks, __ATOMIC_RELAXED),
        .overruns = __atomic_load_n(&rx.overruns, __ATOMIC_RELAXED),
        .interrupts = __atomic_load_n(&rx.interrupts, __ATOMIC_RELAXED),
        .queue_overflows = __atomic_load_n(&rx.queue_overflows, __ATOMIC_RELAXED),
        .worker_interrupts = __atomic_load_n(&rx.worker_interrupts, __ATOMIC_RELAXED),
        .discarded = __atomic_load_n(&rx.discarded, __ATOMIC_RELAXED),
        .interrupt_mode = rx.interrupt_mode};
    unsigned get = __atomic_load_n(&tail, __ATOMIC_RELAXED), put = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    status.queued = (put + RX_QUEUE - get) % RX_QUEUE;
    status.fifo = (read_reg(LCRH) & FIFO_ENABLE) != 0;
    irq_restore(flags);
    return status;
}
