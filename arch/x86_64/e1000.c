/* Intel 82540EM legacy descriptor rings through the PCI MMIO BAR. */
#include "e1000.h"
#include <string.h>

enum {
    CTRL = 0,
    STATUS = 8,
    ICR = 0xc0,
    IMC = 0xd8,
    RCTL = 0x100,
    TCTL = 0x400,
    TIPG = 0x410,
    RDBAL = 0x2800,
    RDLEN = 0x2808,
    RDH = 0x2810,
    RDT = 0x2818,
    TDBAL = 0x3800,
    TDLEN = 0x3808,
    TDH = 0x3810,
    TDT = 0x3818,
    MTA = 0x5200,
    RAL = 0x5400,
    RAH = 0x5404,
    BUFFER_BYTES = 2048,
    RESET = 1u << 26,
    SET_LINK_UP = 1u << 6,
    LINK_UP = 1u << 1,
    ENABLE = 1u << 1,
    DD = 1,
    EOP = 2,
    TX_EOP = 1,
    TX_IFCS = 2,
    TX_RS = 8
};

struct rx_descriptor {
    uint64_t address;
    uint16_t length, checksum;
    uint8_t status, errors;
    uint16_t special;
};
struct tx_descriptor {
    uint64_t address;
    uint16_t length;
    uint8_t checksum_offset, command, status, checksum_start;
    uint16_t special;
};
_Static_assert(sizeof(struct rx_descriptor) == 16 && sizeof(struct tx_descriptor) == 16, "82540 descriptors");
static _Alignas(128) volatile struct rx_descriptor rx[E1000_RING_SIZE];
static _Alignas(128) volatile struct tx_descriptor tx[E1000_RING_SIZE];
static _Alignas(16) unsigned char rx_buffers[E1000_RING_SIZE][BUFFER_BYTES];
static _Alignas(16) unsigned char tx_buffers[E1000_RING_SIZE][BUFFER_BYTES];
static unsigned rx_head, tx_head, tx_tail;
static uintptr_t io;

static uint32_t get(unsigned reg) { return *(volatile const uint32_t *)(io + reg); }
static void set(unsigned reg, uint32_t value) { *(volatile uint32_t *)(io + reg) = value; }
static void ring(unsigned base, const volatile void *descriptors)
{
    uint64_t physical = (uintptr_t)descriptors;
    set(base, (uint32_t)physical);
    set(base + 4, (uint32_t)(physical >> 32));
}

bool e1000_start(uintptr_t registers, uint8_t mac[6])
{
    if (io || !registers || !mac) { return false; }
    io = registers;
    set(IMC, UINT32_MAX);
    set(CTRL, get(CTRL) | RESET);
    unsigned tries = 10000;
    while (tries && (get(CTRL) & RESET)) { --tries; }
    if (!tries) {
        io = 0;
        return false;
    }
    set(IMC, UINT32_MAX);
    (void)get(ICR);
    uint32_t low = get(RAL), high = get(RAH);
    for (unsigned i = 0; i < 4; ++i) { mac[i] = (uint8_t)(low >> (8 * i)); }
    mac[4] = (uint8_t)high;
    mac[5] = (uint8_t)(high >> 8);
    if ((mac[0] & 1) || !(low | (high & 0xffff))) {
        io = 0;
        return false;
    }
    set(RAH, high | (1u << 31));
    set(CTRL, get(CTRL) | SET_LINK_UP);
    set(RCTL, 0);
    set(TCTL, 0);
    for (unsigned i = 0; i < 128; ++i) { set(MTA + i * 4, 0); }
    for (unsigned i = 0; i < E1000_RING_SIZE; ++i) {
        rx[i] = (struct rx_descriptor){.address = (uintptr_t)rx_buffers[i]};
        tx[i] = (struct tx_descriptor){.address = (uintptr_t)tx_buffers[i]};
    }
    rx_head = tx_head = tx_tail = 0;
    ring(RDBAL, rx);
    set(RDLEN, sizeof(rx));
    set(RDH, 0);
    set(RDT, E1000_RING_SIZE - 1);
    ring(TDBAL, tx);
    set(TDLEN, sizeof(tx));
    set(TDH, 0);
    set(TDT, 0);
    set(TIPG, 10u | (8u << 10) | (6u << 20));
    set(TCTL, ENABLE | (1u << 3) | (0x10u << 4) | (0x40u << 12));
    set(RCTL, ENABLE | (1u << 15) | (1u << 26)); /* Broadcast, strip CRC, 2048-byte buffers. */
    return true;
}

void e1000_stop(void)
{
    if (!io) { return; }
    set(IMC, UINT32_MAX);
    set(RCTL, 0);
    set(TCTL, 0);
    (void)get(STATUS);
    io = 0;
}
bool e1000_link(void) { return io && (get(STATUS) & LINK_UP); }

bool e1000_can_send(void)
{
    while (tx_head != tx_tail && (tx[tx_head].status & DD)) { tx_head = (tx_head + 1) % E1000_RING_SIZE; }
    return io && (tx_tail + 1) % E1000_RING_SIZE != tx_head;
}

bool e1000_send(const void *frame, size_t bytes)
{
    if (!frame || bytes < 14 || bytes > E1000_FRAME_MAX || !e1000_can_send()) { return false; }
    memcpy(tx_buffers[tx_tail], frame, bytes);
    tx[tx_tail].status = 0;
    tx[tx_tail].length = (uint16_t)bytes;
    tx[tx_tail].command = TX_EOP | TX_IFCS | TX_RS;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    tx_tail = (tx_tail + 1) % E1000_RING_SIZE;
    set(TDT, tx_tail);
    return true;
}

bool e1000_receive(void *frame, size_t *bytes)
{
    if (!io || !(rx[rx_head].status & DD)) { return false; }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    unsigned length = rx[rx_head].length;
    *bytes = 0;
    if ((rx[rx_head].status & EOP) && !(rx[rx_head].errors & 0x97) && length >= 14 && length <= E1000_FRAME_MAX) {
        memcpy(frame, rx_buffers[rx_head], length);
        *bytes = length;
    }
    rx[rx_head].status = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    set(RDT, rx_head);
    rx_head = (rx_head + 1) % E1000_RING_SIZE;
    return true;
}
