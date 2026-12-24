#ifndef OS_CONSOLE_H
#define OS_CONSOLE_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
enum { CONSOLE_NO_INPUT = -1, CONSOLE_RX_ERROR = -2 };
enum {
    CONSOLE_KEY_UP = 128,
    CONSOLE_KEY_DOWN,
    CONSOLE_KEY_RIGHT,
    CONSOLE_KEY_LEFT,
    CONSOLE_KEY_HOME,
    CONSOLE_KEY_END,
    CONSOLE_KEY_DELETE,
    CONSOLE_KEY_PAGE_UP,
    CONSOLE_KEY_PAGE_DOWN,
    CONSOLE_KEY_VT1,
    CONSOLE_KEY_VT2,
    CONSOLE_KEY_VT3,
    CONSOLE_KEY_VT4
};
struct uart_rx_status {
    uint64_t bytes, framing, parity, breaks, overruns;
    uint64_t interrupts, queue_overflows;
    uint64_t worker_interrupts, discarded;
    unsigned queued;
    bool fifo, interrupt_mode;
};
bool uart_init(uintptr_t base, uint32_t clock, uint32_t baud);
bool uart_attach_firmware(uintptr_t base);
void uart_putc(char c);
int uart_getc(void);
struct uart_rx_status uart_rx_status(void);
/* The route owner disables the source and waits for its producer before
 * changing modes. The monitor and EL0 terminal share one boot CPU reader. */
void uart_rx_interrupt_enable(bool);
void uart_rx_interrupt_mask(void);
void uart_rx_interrupt(bool worker);
void uart_drain(void);
/* Console transmit ring (drivers/uart/pl011.c). uart_tx_service() runs on
 * the boot CPU's periodic tick. uart_tx_throttle(n) is a diagnostic that
 * lets only n bytes per tick into the FIFO (0 turns it off), so QEMU's
 * never-full FIFO behaves like a slow serial line. */
struct uart_tx_status {
    uint64_t direct, queued, drained, synchronous, full_waits, services;
    unsigned peak, pending, throttle;
    bool enabled;
};
void uart_tx_service(void);
void uart_tx_throttle(unsigned bytes_per_tick);
struct uart_tx_status uart_tx_status(void);
/* Normalizes CRLF and reports RX errors after discarding through Enter. */
int console_getc(void);
/* Printable ASCII, max 128 bytes. No echo; empty/invalid/overflow input is
 * rejected and wiped. Backspace/Delete edit, Ctrl+U clears, Ctrl+C cancels
 * on Enter. Consume the whole line so rejected input cannot enter monitor. */
bool console_read_secret(unsigned char *, size_t capacity, size_t *actual);
void console_putc(char c);
void console_terminal_putc(char c, bool postprocess);
void console_write(const char *text);
void console_hex(uint64_t value);
void console_u64(uint64_t value);
void console_memory_size(uint64_t bytes);
#endif
