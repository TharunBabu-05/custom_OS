#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xhci_test.h"
void ring_tests(void);
static struct xhci_test_memory memory;
enum drain_fault { DRAIN_VALID, DRAIN_WRONG_POINTER, DRAIN_WRONG_CYCLE, DRAIN_WRONG_CODE, DRAIN_BAD_DEQUEUE };
struct model {
    uint32_t reg[0x5000 / 4], writes;
    uint64_t time;
    unsigned mode, next_command, next_event, next_ep;
    unsigned connect_reads, reconnect_reads, port_reads;
    unsigned irq_deliveries;
    bool irq, drop_irq, stuck_irq, auto_clear_ip, missing_busy, drain, in_ack;
    enum drain_fault drain_fault;
};
static bool rd(void *context, uint32_t offset, uint32_t *value)
{
    struct model *m = context;
    assert(!(offset & 3) && offset < sizeof(m->reg));
    if (offset == 0x440 && m->connect_reads && ++m->port_reads == m->connect_reads) { m->reg[offset / 4] = 0x603; }
    *value = m->reg[offset / 4];
    return true;
}
static bool map(void *context, const void *p, size_t n, uint64_t *bus)
{
    struct model *m = context;
    if (m->mode == 1) { return false; }
    assert((uintptr_t)p >= (uintptr_t)&memory && (uintptr_t)p - (uintptr_t)&memory + n <= sizeof(memory));
    *bus = 0x1000000000ULL + (uintptr_t)p - (uintptr_t)&memory;
    return true;
}
static uint64_t pair(const struct model *m, unsigned offset)
{ return (uint64_t)m->reg[offset / 4 + 1] << 32 | m->reg[offset / 4]; }
static uint32_t word(const unsigned char *p)
{
    uint32_t value;
    memcpy(&value, p, 4);
    return value;
}
static void enum_event(struct model *m, uint64_t pointer, unsigned type)
{
    assert(m->next_event < 256);
    memory.event[m->next_event++] = (struct xhci_trb){
        (uint32_t)pointer, (uint32_t)(pointer >> 32), 1u << 24,
        (type << 10) | (1u << 24) | (type == 32 ? 1u << 16 : 0) | 1};
}
static bool wr(void *context, uint32_t offset, uint32_t value)
{
    struct model *m = context;
    ++m->writes;
    assert(
        offset == 0x40 || offset == 0x44 || offset == 0x58 || offset == 0x5c || offset == 0x70 || offset == 0x74 ||
        offset == 0x78 || offset == 0x2020 || offset == 0x2024 || offset == 0x2028 || offset == 0x2030 ||
        offset == 0x2034 || offset == 0x2038 || offset == 0x203c || offset == 0x1000 ||
        (m->mode >= 9 && (offset == 0x440 || offset == 0x1004)));
    if (offset == 0x440) {
        m->reg[offset / 4] = 1 | 2 | 512 | ((m->mode == 9 ? 3u : 1u) << 10);
        return true;
    }
    if (m->mode >= 9 && offset == 0x1000 && m->next_command >= 4) {
        unsigned at = m->next_command++, type = memory.command[at].control >> 10 & 63;
        if (type == 9) {
            assert(!memory.command[at].parameter_lo);
        } else if (type == 11) {
            assert(
                word(memory.input + 4) == 3 && word(memory.input + 64) == ((m->mode == 9 ? 3u : 1u) << 20 | 1u << 27));
            assert(word(memory.input + 68) == 1u << 16);
            assert(word(memory.input + 132) == ((3u << 1) | (4u << 3) | ((m->mode == 9 ? 64u : 8u) << 16)));
            assert(word(memory.input + 136) == (offsetof(struct xhci_test_memory, ep0) | 1));
            for (unsigned i = 0; i < 128; ++i) { memory.output[i] = memory.input[64 + i]; }
        } else if (type == 13) {
            assert(word(memory.input + 4) == 2 && (word(memory.input + 132) >> 16) == 64);
        } else {
            assert(m->mode >= 11 && type == 10 && (memory.command[at].control >> 24) == 1);
        }
        enum_event(m, 0x1000000000ULL + at * 16, 33);
        return true;
    }
    if (offset == 0x1004) {
        assert(value == 1);
        unsigned at = m->next_ep;
        m->next_ep += 3;
        struct xhci_trb *setup = &memory.ep0[at], *data = &memory.ep0[at + 1], *status = &memory.ep0[at + 2];
        unsigned descriptor = setup->parameter_lo >> 24, n = setup->parameter_hi >> 16;
        assert(setup->parameter_lo == ((descriptor << 24) | 0x680) && setup->status == 8);
        assert(setup->control == ((2u << 10) | (1u << 6) | (3u << 16) | 1));
        assert(data->status == n && data->control == ((3u << 10) | (1u << 16) | 1));
        assert(
            ((uint64_t)data->parameter_hi << 32 | data->parameter_lo) ==
            0x1000000000ULL + offsetof(struct xhci_test_memory, data));
        assert(status->control == ((4u << 10) | (1u << 5) | 1));
        const unsigned char device[] = {18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1};
        const unsigned char config[] = {9,    2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0,    0, 2, 8, 6,
                                        0x50, 0, 7,  5, 2, 2, 0, 2,    0,  7, 5, 0x81, 2, 0, 2, 0};
        const unsigned char hid[] = {9, 2, 25, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0,
                                     1, 3, 1,  1, 0, 7, 5, 0x81, 3,  8, 0, 10};
        unsigned length = m->mode == 12 ? sizeof(hid) : sizeof(config);
        assert(descriptor == 1 ? (n == 8 || n == 18) : (descriptor == 2 && (n == 9 || n == length)));
        memcpy(memory.data, descriptor == 1 ? device : m->mode == 12 ? hid : config, n);
        enum_event(m, 0x1000000000ULL + offsetof(struct xhci_test_memory, ep0) + (at + 2) * 16, 32);
        return true;
    }
    if (offset == 0x40) {
        if (value & 2) {
            if (m->mode == 3) {
                m->reg[offset / 4] = value;
                return true;
            }
            if (m->reconnect_reads) {
                m->reg[0x440 / 4] = 512;
                m->connect_reads = m->reconnect_reads;
                m->port_reads = 0;
            }
            m->reg[offset / 4] = 0;
            m->reg[0x44 / 4] = 1;
            return true;
        }
        assert(!(value & 8) && (!(value & 4) || (m->irq && (value & 1))));
        m->reg[offset / 4] = value;
        if (m->mode != 2) { m->reg[0x44 / 4] = (value & 1) ? 0 : 1; }
        return true;
    }
    if (offset == 0x44) {
        m->reg[offset / 4] &= ~value;
        return true;
    }
    if (m->irq && offset == 0x2020) {
        uint32_t old = m->reg[offset / 4];
        m->reg[offset / 4] = (value & 2) | (old & 1 & (~value | m->stuck_irq));
        return true;
    }
    if (m->irq && offset == 0x2038) {
        if (m->drain && m->next_command) { assert(m->in_ack); }
        if (!m->in_ack || m->drain_fault != DRAIN_BAD_DEQUEUE) {
            m->reg[offset / 4] = (value & ~8u) | (m->reg[offset / 4] & ~value & 8u);
        }
        return true;
    }
    m->reg[offset / 4] = value;
    if (offset == 0x1000) {
        assert(value == 0 && m->reg[0x40 / 4] == (m->irq ? 5u : 1u));
        assert(pair(m, 0x58) == (0x1000000000ULL | 1));
        assert(pair(m, 0x70) == 0x1000000000ULL + offsetof(struct xhci_test_memory, dcbaa));
        assert(pair(m, 0x2030) == 0x1000000000ULL + offsetof(struct xhci_test_memory, erst));
        assert(
            memory.erst.base == 0x1000000000ULL + offsetof(struct xhci_test_memory, event) && memory.erst.size == 256);
        assert(memory.dcbaa[0] == 0x1000000000ULL + offsetof(struct xhci_test_memory, scratch_array));
        for (unsigned i = 0; i < 2; ++i) {
            assert(memory.scratch_array[i] == 0x1000000000ULL + offsetof(struct xhci_test_memory, scratch) + i * 4096);
        }
        if (m->irq) {
            unsigned at = m->next_command++;
            if (m->drain) {
                const unsigned commands = XHCI_RING_TRBS - 1;
                unsigned index = at % commands, cycle = 1u ^ ((at / commands) & 1u);
                unsigned next = (at + 1) % commands, next_cycle = 1u ^ (((at + 1) / commands) & 1u);
                assert(
                    at < XHCI_DRAIN_NOOPS && memory.command[index].control == ((23u << 10) | cycle) &&
                    (memory.command[next].control & 1) != next_cycle && m->reg[0x2020 / 4] == 2);
                if (!next) { assert(memory.command[commands].control == ((6u << 10) | 2 | cycle)); }
                unsigned event_index = at % XHCI_RING_TRBS, event_cycle = 1u ^ ((at / XHCI_RING_TRBS) & 1u);
                assert(pair(m, 0x2038) == memory.erst.base + event_index * 16);
                bool bad_pointer = m->drain_fault == DRAIN_WRONG_POINTER;
                bool bad_cycle = m->drain_fault == DRAIN_WRONG_CYCLE && at == XHCI_RING_TRBS;
                memory.event[event_index] = (struct xhci_trb){
                    (index + bad_pointer) * 16, 0x10, (m->drain_fault == DRAIN_WRONG_CODE ? 5u : 1u) << 24,
                    (33u << 10) | (event_cycle ^ bad_cycle)};
            } else {
                assert(
                    at < 4 && memory.command[at].control == ((23u << 10) | 1) && !memory.command[at + 1].control &&
                    m->reg[0x2020 / 4] == 2);
                enum_event(m, 0x1000000000ULL + at * 16, 33);
            }
            m->reg[0x44 / 4] |= 8 | 16;
            if (!m->auto_clear_ip) { m->reg[0x2020 / 4] |= 1; }
            if (!m->missing_busy) {
                m->reg[0x2038 / 4] |= 8;
            } else {
                m->reg[0x2038 / 4] &= ~8u;
            }
            return true;
        }
        if (m->mode == 4) { return true; } /* No DMA completion. */
        unsigned at = 0;
        if (m->mode == 7) { memory.event[at++] = (struct xhci_trb){1u << 24, 0, 0, (34u << 10) | 1}; }
        for (unsigned i = 0; i < 4; ++i) {
            assert(memory.command[i].control == ((23u << 10) | 1));
            uint64_t pointer = 0x1000000000ULL + i * 16;
            if (m->mode == 5) { pointer += 16; }
            memory.event[at++] = (struct xhci_trb){
                (uint32_t)pointer, (uint32_t)(pointer >> 32), (m->mode == 6 ? 5u : 1u) << 24, (33u << 10) | 1};
        }
        m->next_command = 4;
        m->next_event = at;
    }
    return true;
}
static void barrier(void *context) { (void)context; }
static uint64_t ticks(void *context) { return ++((struct model *)context)->time; }
static void seed(struct model *m)
{
    memset(m, 0, sizeof(*m));
    m->reg[0] = 0x01100040;
    m->reg[1] = (3u << 24) | (4u << 8) | 64;
    m->reg[2] = 2u << 27;
    m->reg[4] = 5;
    m->reg[5] = 0x1000;
    m->reg[6] = 0x2000;
    m->reg[0x40 / 4] = 13;
    m->reg[0x44 / 4] = 0x18;
    m->reg[0x48 / 4] = 1;
}
static bool wait_irq(void *context, unsigned count)
{
    struct xhci_irq_probe *probe = context;
    struct model *m = probe->io.observer.context;
    if (m->drop_irq) { return false; }
    m->in_ack = true;
    bool acked = xhci_irq_ack(probe);
    m->in_ack = false;
    if (!acked) { return false; }
    assert((m->reg[0x44 / 4] & 24) == 16 && m->reg[0x2020 / 4] == 2);
    if (m->drain) { assert(pair(m, 0x2038) == memory.erst.base + (count % XHCI_RING_TRBS) * 16); }
    return ++m->irq_deliveries == count;
}
static void irq_tests(void)
{
    struct model m;
    struct xhci_irq_probe probe;
    const struct xhci_test_io io = {{rd, &m, sizeof(m.reg)}, wr, map, barrier, ticks, 100};
    seed(&m);
    assert(!xhci_irq_prepare(&probe, &io, XHCI_IRQ_INTX, wait_irq, &probe) && !m.writes);
    for (unsigned trial = 0; trial < 6; ++trial) {
        seed(&m);
        m.irq = true;
        m.drop_irq = trial == 1;
        m.stuck_irq = trial == 2;
        enum xhci_irq_mode mode = trial == 3 || trial == 4 ? XHCI_IRQ_MSIX : XHCI_IRQ_INTX;
        m.auto_clear_ip = trial >= 3;
        m.missing_busy = trial == 4;
        m.reg[0x40 / 4] = 0;
        m.reg[0x44 / 4] = 1;
        assert(xhci_irq_prepare(&probe, &io, mode, wait_irq, &probe) && !xhci_irq_ack(&probe) && !m.writes);
        struct xhci_test_state state = {0};
        bool success = trial == 0 || trial == 3;
        assert(xhci_ring_irq_test(&probe, &memory, &state) == (success ? XHCI_TEST_OK : XHCI_TEST_IRQ));
        assert(state.halted && !m.reg[0x40 / 4] && state.completed == (success ? 4u : 0u));
        assert(m.irq_deliveries == (success ? 4u : 0u));
    }
    puts(
        "PASS: xHCI INTx/MSI-X acknowledgement, automatically cleared IP, unrelated status and missed/stuck IRQ halt.");
}

static void drain_tests(void)
{
    struct model m;
    struct xhci_irq_probe probe;
    const struct xhci_test_io io = {{rd, &m, sizeof(m.reg)}, wr, map, barrier, ticks, 100};
    for (enum drain_fault fault = DRAIN_VALID; fault <= DRAIN_BAD_DEQUEUE; ++fault) {
        seed(&m);
        m.irq = m.drain = m.auto_clear_ip = true;
        m.drain_fault = fault;
        m.reg[0x40 / 4] = 0;
        m.reg[0x44 / 4] = 1;
        m.reg[0x440 / 4] = 1;
        assert(!xhci_irq_prepare(&probe, &io, XHCI_IRQ_DRAIN, wait_irq, &probe) && !m.writes);
        m.reg[0x440 / 4] = 0;
        assert(xhci_irq_prepare(&probe, &io, XHCI_IRQ_DRAIN, wait_irq, &probe));
        m.reg[0x44 / 4] = 8;
        m.reg[0x2020 / 4] = 2;
        m.reg[0x2038 / 4] = 8;
        assert(!xhci_irq_ack(&probe) && !m.writes); /* No published command. */
        m.reg[0x44 / 4] = 1;
        m.reg[0x2020 / 4] = 0;
        m.reg[0x2038 / 4] = 0;
        struct xhci_test_state state = {0};
        assert(xhci_ring_irq_test(&probe, &memory, &state) == (fault == DRAIN_VALID ? XHCI_TEST_OK : XHCI_TEST_IRQ));
        unsigned retired = fault == DRAIN_VALID ? XHCI_DRAIN_NOOPS : fault == DRAIN_WRONG_CYCLE ? XHCI_RING_TRBS : 0;
        assert(state.halted && !m.reg[0x40 / 4] && state.completed == retired && state.worker_completed == retired);
        assert(probe.retired == retired && m.irq_deliveries == retired);
    }
    puts(
        "PASS: worker drain, both ring wraps, empty controller gate, stale cycle, invalid pointer/code and ERDP readback.");
}
static void storage_connection_tests(void)
{
    struct model m;
    seed(&m);
    m.mode = 12;
    struct xhci_test_io io = {{rd, &m, sizeof(m.reg)}, wr, map, barrier, ticks, 100};
    struct xhci_test_state state = {0};
    m.reg[4] |= 0x100u << 16;
    m.reg[0x400 / 4] = 0x02000002;
    m.reg[0x404 / 4] = 0x20425355;
    m.reg[0x408 / 4] = 0x0301;
    m.reg[0x440 / 4] = 0xa03;
    struct usb_device_info info;
    struct block_device disk = {0};
    assert(
        xhci_storage_start(&io, &memory, &state, &info, &disk) == XHCI_TEST_NO_PORT && !state.attempted && !m.writes);
    m.reg[0x440 / 4] = 512;
    m.connect_reads = 3;
    m.reconnect_reads = 5;
    assert(xhci_storage_start(&io, &memory, &state, &info, &disk) == XHCI_TEST_NO_BOT && state.halted);
    assert(info.identified && !info.mass_storage && !disk.read && !memory.dcbaa[1] && m.next_command == 8);
    seed(&m);
    m.mode = 12;
    state = (struct xhci_test_state){0};
    m.reg[4] |= 0x100u << 16;
    m.reg[0x400 / 4] = 0x02000002;
    m.reg[0x404 / 4] = 0x20425355;
    m.reg[0x408 / 4] = 0x0301;
    m.reg[0x440 / 4] = 0x603;
    m.reconnect_reads = 1000;
    assert(xhci_storage_start(&io, &memory, &state, &info, &disk) == XHCI_TEST_NO_PORT);
    assert(state.attempted && state.halted && state.phase == XHCI_PORT && !state.usb_requests && !disk.read);
    puts("PASS: bounded USB2 connection wait around reset, low-speed skip and HID-only cleanup");
}
static void dma_tests(void)
{
    struct model m = {0};
    struct xhci_observer bridge = {rd, &m, sizeof(m.reg)};
    struct pi5_dma_window window;
    m.reg[0x4034 / 4] = 19;
    m.reg[0x4038 / 4] = 16;
    m.reg[0x40b4 / 4] = 1;
    assert(pi5_dma_window_read(&bridge, &window) && window.size == (1ULL << 34));
    uint64_t address;
    assert(pi5_dma_address(&window, 0x80000, 4096, &address) && address == 0x1000080000ULL);
    assert(!pi5_dma_address(&window, window.size - 1, 2, &address));
    assert(!pi5_dma_address(&window, UINT64_MAX, 2, &address));
    m.reg[0x40b4 / 4] = 0;
    assert(!pi5_dma_window_read(&bridge, &window));
    m.reg[0x40b4 / 4] = 1;
    m.reg[0x4034 / 4] = 0;
    assert(!pi5_dma_window_read(&bridge, &window));
    m.reg[0x4034 / 4] = 21;
    m.reg[0x4038 / 4] = 0;
    assert(pi5_dma_window_read(&bridge, &window));
    assert(window.bus == 0 && window.cpu == 0 && window.size == 0x1000000000ULL);
    assert(pi5_dma_address(&window, 0x80000, 4096, &address) && address == 0x80000);
    m.reg[0x4038 / 4] = 8;
    assert(!pi5_dma_window_read(&bridge, &window));
    m.reg[0x4034 / 4] = 19;
    m.reg[0x4038 / 4] = 16;
    m.reg[0x188 / 4] = 4;
    assert(!pi5_dma_window_read(&bridge, &window));
    FILE *f = fopen(".dist/rpi5-firmware/bcm2712-rpi-5-b.dtb", "rb");
    assert(f);
    assert(!fseek(f, 0, SEEK_END));
    long n = ftell(f);
    rewind(f);
    unsigned char *data = malloc((size_t)n);
    assert(data && fread(data, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    assert(pi5_dma_description(data, (size_t)n));
    assert(!pi5_dma_description(data, (size_t)n - 1));
    free(data);
    puts("PASS: live BAR2/remap decoding, RP1 DMA description, mapped bounds and invalid-window rejection");
}
void ring_tests(void)
{
    irq_tests();
    drain_tests();
    struct model m;
    seed(&m);
    struct xhci_test_io io = {{rd, &m, sizeof(m.reg)}, wr, map, barrier, ticks, 100};
    struct xhci_test_state state = {0};
    assert(xhci_ring_test(&io, &memory, &state) == XHCI_TEST_OK && state.completed == 4 && state.halted);
    unsigned writes = m.writes;
    assert(xhci_ring_test(&io, &memory, &state) == XHCI_TEST_USED && m.writes == writes);
    for (unsigned mode = 1; mode <= 7; ++mode) {
        seed(&m);
        m.mode = mode;
        state = (struct xhci_test_state){0};
        enum xhci_test_result r = xhci_ring_test(&io, &memory, &state);
        if (mode == 1) {
            assert(r == XHCI_TEST_DMA && !m.writes && !state.attempted);
        } else if (mode <= 4) {
            assert(r == XHCI_TEST_TIMEOUT && state.attempted);
        } else if (mode <= 6) {
            assert(r == XHCI_TEST_EVENT && state.halted);
        } else {
            assert(r == XHCI_TEST_OK && state.completed == 4 && state.halted);
        }
    }
    seed(&m);
    state = (struct xhci_test_state){0};
    m.reg[2] = 17u << 27;
    assert(xhci_ring_test(&io, &memory, &state) == XHCI_TEST_LAYOUT && !m.writes);
    seed(&m);
    m.reg[4] |= 0x100u << 16;
    m.reg[0x400 / 4] = 1 | (1u << 16);
    state = (struct xhci_test_state){0};
    assert(xhci_ring_test(&io, &memory, &state) == XHCI_TEST_LEGACY && !m.writes);
    puts(
        "PASS: exact xHCI halt/reset/setup/No-op engine, DMA and scratchpad wiring, completion matching, timeout/error cleanup and retry refusal");
    dma_tests();
    for (unsigned mode = 9; mode <= 10; ++mode) {
        seed(&m);
        m.mode = mode;
        state = (struct xhci_test_state){0};
        m.reg[4] |= 0x100u << 16;
        m.reg[0x400 / 4] = 0x02000002;
        m.reg[0x404 / 4] = 0x20425355;
        m.reg[0x408 / 4] = 0x0301;
        m.reg[0x440 / 4] = 1 | 2 | 512 | ((mode == 9 ? 3u : 1u) << 10);
        struct usb_device_info device;
        assert(xhci_device_test(&io, &memory, &state, &device) == XHCI_TEST_OK && state.halted && state.usb_requests);
        assert(device.identified && device.mass_storage && device.vendor == 0x1234 && device.max_packet == 64);
        assert(m.next_command == (mode == 9 ? 6u : 7u) && m.next_ep == 12);
    }
    puts(
        "PASS: 64-byte context ABI, slot/address/control TRBs, full-speed packet-size evaluation and descriptor completion matching");
    seed(&m);
    m.mode = 11;
    state = (struct xhci_test_state){0};
    m.reg[4] |= 0x100u << 16;
    m.reg[0x400 / 4] = 0x02000002;
    m.reg[0x404 / 4] = 0x20425355;
    m.reg[0x408 / 4] = 0x0301;
    m.reg[0x440 / 4] = 1 | 512 | (1u << 10);
    const struct xhci_accessory empty = {.port = 2}, probe = {.port = 1};
    assert(xhci_accessory_test(&io, &memory, &state, &empty) == XHCI_TEST_UNSUPPORTED && !m.writes);
    assert(xhci_accessory_test(&io, &memory, &state, &probe) == XHCI_TEST_OK && state.halted && !memory.dcbaa[1]);
    assert(m.next_command == 8 && m.next_ep == 12);
    puts("PASS: standalone accessory preflight, selected-port enumeration and verified slot/controller cleanup");
    storage_connection_tests();
}
