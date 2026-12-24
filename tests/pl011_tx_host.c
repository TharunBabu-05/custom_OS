/* The PL011 console transmit ring (drivers/uart/pl011.c, kernel plan task
 * 525) against a simulated 32-byte transmit FIFO. Every byte must reach
 * the wire once and in order: direct writes, queued bytes drained by the
 * tick, a full ring that waits for the FIFO, the diagnostic throttle, and
 * the flush when the periodic timer stops (panic) or uart_drain() runs. */
#include "console.h"
#include "irq.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { DR = 0x00, FR = 0x18, FIFO_DEPTH = 32, WIRE_MAX = 1 << 16, TX_FULL = 1u << 5, TX_BUSY = 1u << 3 };

static unsigned char fifo[FIFO_DEPTH], wire[WIRE_MAX];
static unsigned fifo_count, wire_count, drain_on_poll, polls;
static bool timer_running = true;

static void drain(unsigned bytes)
{
    while (bytes-- && fifo_count) {
        assert(wire_count < WIRE_MAX);
        wire[wire_count++] = fifo[0];
        memmove(fifo, fifo + 1, --fifo_count);
    }
}

uint32_t pl011_test_read(unsigned offset)
{
    if (offset != FR) { return 0; }
    /* Every drain_on_poll-th status poll lets the line send one byte. */
    if (drain_on_poll && !(++polls % drain_on_poll)) { drain(1); }
    return (fifo_count >= FIFO_DEPTH ? TX_FULL : 0) | (fifo_count ? TX_BUSY : 0);
}

void pl011_test_write(unsigned offset, uint32_t value)
{
    if (offset != DR) { return; }
    assert(fifo_count < FIFO_DEPTH);
    fifo[fifo_count++] = (unsigned char)value;
}

uint64_t irq_save(void) { return 0; }
void irq_restore(uint64_t saved) { (void)saved; }
bool irq_timer_running(void) { return timer_running; }
uint64_t timer_ticks(void)
{
    static uint64_t now;
    return now += 1000;
}
uint64_t timer_frequency(void) { return 1000000; }

static unsigned char sent[WIRE_MAX];
static unsigned sent_count;

static void put(unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned char c = (unsigned char)(sent_count * 7 + 3);
        sent[sent_count++] = c;
        uart_putc((char)c);
    }
}

static void settle(void)
{
    for (unsigned tick = 0; tick < 100000 && uart_tx_status().pending; ++tick) {
        drain(FIFO_DEPTH);
        uart_tx_service();
    }
    drain(FIFO_DEPTH * 2);
    assert(!uart_tx_status().pending && !fifo_count);
    assert(wire_count == sent_count && !memcmp(wire, sent, sent_count));
}

int main(void)
{
    assert(uart_init(0x09000000, 24000000, 115200));
    /* A FIFO with room: every byte goes straight out. */
    put(16);
    struct uart_tx_status s = uart_tx_status();
    assert(s.enabled && s.direct == 16 && !s.queued);
    settle();
    /* A full FIFO: bytes wait in the ring and the tick drains them. */
    put(FIFO_DEPTH + 200);
    s = uart_tx_status();
    assert(s.queued == 200 && s.pending == 200 && s.peak >= 200 && !s.full_waits);
    settle();
    /* More than the ring holds while the FIFO is stuck: putc waits for
     * the line (simulated by draining on each status poll), never drops. */
    put(FIFO_DEPTH + 4095);
    assert(uart_tx_status().pending == 4095);
    drain_on_poll = 50;
    put(500);
    drain_on_poll = 0;
    s = uart_tx_status();
    assert(s.full_waits > 0);
    settle();
    /* The throttle makes a never-full FIFO (QEMU) behave like a slow line. */
    uart_tx_throttle(16);
    uint64_t queued = uart_tx_status().queued;
    for (unsigned round = 0; round < 20; ++round) {
        put(40);
        drain(FIFO_DEPTH);
        uart_tx_service();
        drain(FIFO_DEPTH);
    }
    assert(uart_tx_status().queued > queued);
    uart_tx_throttle(0);
    settle();
    /* A stopped timer (irq_fatal_stop) flushes the ring before the next
     * byte, so a panic message follows everything printed before it. */
    put(FIFO_DEPTH + 64);
    assert(uart_tx_status().pending == 64);
    timer_running = false;
    drain_on_poll = 1;
    put(10);
    assert(!uart_tx_status().pending && uart_tx_status().synchronous >= 10);
    drain_on_poll = 0;
    timer_running = true;
    settle();
    /* uart_drain() (before a reset) empties the ring. */
    put(FIFO_DEPTH + 50);
    drain_on_poll = 1;
    uart_drain();
    drain_on_poll = 0;
    settle();
    printf(
        "PASS: console TX ring kept %u bytes in order through direct writes, tick drains, a full ring, "
        "the throttle, a stopped timer and uart_drain().\n",
        sent_count);
    return 0;
}
