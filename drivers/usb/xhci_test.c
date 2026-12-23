/* Polling one-shot controller setup and No-op check, optionally followed by
 * descriptor diagnostics or a persistent read-only storage session. */
#include "xhci_test.h"
enum { CMD_RUN = 1, CMD_IRQ = 4, STS_HALTED = 1, STS_EVENT_IRQ = 8, IMAN_PENDING = 1, IMAN_ENABLE = 2, ERDP_BUSY = 8 };
enum { TRB_LINK = 6, TRB_NOOP = 23, TRB_COMMAND_COMPLETE = 33, COMMAND_TRBS = XHCI_RING_TRBS - 1 };
static bool rd(const struct xhci_test_io *io, uint32_t offset, uint32_t *value)
{
    if ((offset & 3) || offset > io->observer.span || io->observer.span - offset < 4) { return false; }
    return io->observer.read32(io->observer.context, offset, value) && *value != UINT32_MAX;
}
static bool wr(const struct xhci_test_io *io, uint32_t offset, uint32_t value)
{
    if ((offset & 3) || offset > io->observer.span || io->observer.span - offset < 4) { return false; }
    return io->write32(io->observer.context, offset, value);
}
static bool wr64(const struct xhci_test_io *io, uint32_t offset, uint64_t value)
{ return wr(io, offset, (uint32_t)value) && wr(io, offset + 4, (uint32_t)(value >> 32)); }
static enum xhci_test_result wait_bits(const struct xhci_test_io *io, uint32_t offset, uint32_t mask, uint32_t wanted)
{
    uint64_t start = io->ticks(io->observer.context);
    for (unsigned spin = 0; spin < 20000000; ++spin) {
        uint32_t value;
        if (!rd(io, offset, &value)) { return XHCI_TEST_IO; }
        if ((value & mask) == wanted) { return XHCI_TEST_OK; }
        if (io->ticks(io->observer.context) - start >= io->hz * 2) { break; }
    }
    return XHCI_TEST_TIMEOUT;
}
static bool map(const struct xhci_test_io *io, const void *p, size_t n, uint64_t alignment, uint64_t *dma)
{
    return !((uintptr_t)p & (alignment - 1)) && io->map_dma(io->observer.context, p, n, dma) &&
        !(*dma & (alignment - 1)) && n && n - 1 <= UINT64_MAX - *dma;
}
bool xhci_irq_prepare(
    struct xhci_irq_probe *probe, const struct xhci_test_io *io, enum xhci_irq_mode mode,
    bool (*wait)(void *, unsigned), void *context)
{
    struct xhci_snapshot snapshot;
    uint32_t rt, iman;
    if (!probe || !io || !wait || (unsigned)mode > XHCI_IRQ_MSI ||
        xhci_observe(&io->observer, &snapshot) != USB_PROBE_OK || (snapshot.command & (CMD_RUN | CMD_IRQ | 2u)) ||
        !(snapshot.status & STS_HALTED) || (snapshot.status & STS_EVENT_IRQ) || !snapshot.interrupters ||
        !rd(io, 24, &rt)) {
        return false;
    }
    rt &= ~31u;
    if (rt < snapshot.cap_length + 0x400u + (unsigned)snapshot.ports * 16 || rt > 0xbfc0 || !rd(io, rt + 0x20, &iman) ||
        (iman & (IMAN_PENDING | IMAN_ENABLE))) {
        return false;
    }
    if (mode == XHCI_IRQ_DRAIN) {
        for (unsigned i = 0; i < snapshot.ports; ++i) {
            if (snapshot.port[i].status & 1) { return false; }
        }
    }
    *probe = (struct xhci_irq_probe){
        .io = *io,
        .status = snapshot.cap_length + 4u,
        .iman = rt + 0x20,
        .wait = wait,
        .context = context,
        .mode = mode};
    return true;
}

static bool worker_event(const struct xhci_irq_probe *probe, unsigned cursor)
{
    const struct xhci_test_io *io = &probe->io;
    const volatile struct xhci_trb *event = &probe->events[cursor % XHCI_RING_TRBS];
    uint32_t control = event->control;
    unsigned cycle = 1u ^ ((cursor / XHCI_RING_TRBS) & 1u);
    if ((control & 1) != cycle || (control >> 10 & 63) != TRB_COMMAND_COMPLETE) { return false; }
    io->barrier(io->observer.context);
    uint64_t pointer = (uint64_t)event->parameter_hi << 32 | event->parameter_lo;
    return pointer == probe->command_dma + (cursor % COMMAND_TRBS) * sizeof(*event) && (event->status >> 24) == 1;
}

bool xhci_irq_ack(void *context)
{
    struct xhci_irq_probe *probe = context;
    const struct xhci_test_io *io = &probe->io;
    uint32_t status, iman, erdp;
    if (!rd(io, probe->status, &status) || !(status & STS_EVENT_IRQ) || !rd(io, probe->iman, &iman) ||
        !(iman & IMAN_ENABLE)) {
        return false;
    }
    if (probe->mode != XHCI_IRQ_INTX) {
        /* A posted message can clear IP in hardware. EHB remains until the
         * ring owner advances ERDP, so it still confirms an outstanding event. */
        if (!rd(io, probe->iman + 0x18, &erdp) || !(erdp & ERDP_BUSY)) { return false; }
    } else if (!(iman & IMAN_PENDING)) {
        return false;
    }
    unsigned next = 0;
    if (probe->mode == XHCI_IRQ_DRAIN) {
        next = __atomic_load_n(&probe->submitted, __ATOMIC_ACQUIRE);
        if (!next || next > XHCI_DRAIN_NOOPS || next != probe->retired + 1 || !worker_event(probe, next - 1)) {
            return false;
        }
    }
    bool cleared = wr(io, probe->status, STS_EVENT_IRQ) &&
        (!(iman & IMAN_PENDING) || wr(io, probe->iman, IMAN_ENABLE | IMAN_PENDING)) && rd(io, probe->status, &status) &&
        !(status & STS_EVENT_IRQ) && rd(io, probe->iman, &iman) && (iman & (IMAN_PENDING | IMAN_ENABLE)) == IMAN_ENABLE;
    if (!cleared || !next) { return cleared; }
    uint32_t offset = probe->iman + 0x18;
    uint64_t dequeue = probe->event_dma + (next % XHCI_RING_TRBS) * sizeof(struct xhci_trb);
    /* The aligned event segment stays within one page. Only its low pointer
     * changes, and the same write clears EHB. */
    if (!wr(io, offset, (uint32_t)dequeue | ERDP_BUSY) || !rd(io, offset, &erdp) || (erdp & ~7u) != (uint32_t)dequeue) {
        return false;
    }
    __atomic_store_n(&probe->retired, next, __ATOMIC_RELEASE);
    return true;
}

static enum xhci_test_result wait_storage_port(const struct xhci_test_io *io, struct xhci_snapshot *snapshot)
{
    uint64_t start = io->ticks(io->observer.context);
    uint64_t budget = io->hz / 4 + 1;
    /* After HCRST a root port can report disconnected while the link
     * comes back. Sample PORTSC before deciding that storage is absent. */
    for (unsigned poll = 0; poll < 20000000; ++poll) {
        for (unsigned i = 0; i < snapshot->ports; ++i) {
            struct usb_port_snapshot *port = &snapshot->port[i];
            if (port->protocol_major != 2 && port->protocol_major != 3) { continue; }
            if (!rd(io, snapshot->cap_length + 0x400 + i * 16, &port->status)) { return XHCI_TEST_IO; }
            if (xhci_storage_candidate(port)) { return XHCI_TEST_OK; }
        }
        if (io->ticks(io->observer.context) - start >= budget) { break; }
    }
    return XHCI_TEST_NO_PORT;
}

static enum xhci_test_result consume_noops(
    const struct xhci_test_io *io, const struct xhci_test_memory *m, struct xhci_test_state *s, unsigned op,
    unsigned rt, unsigned ports, unsigned goal, unsigned *consumed)
{
    uint64_t start = io->ticks(io->observer.context);
    for (unsigned spin = 0; spin < 20000000 && s->completed < goal; ++spin) {
        const volatile struct xhci_trb *event = &m->event[*consumed];
        uint32_t control = event->control;
        if ((control & 1) == 1) {
            io->barrier(io->observer.context);
            uint64_t pointer = (uint64_t)event->parameter_hi << 32 | event->parameter_lo;
            uint32_t status = event->status;
            s->last_pointer = pointer;
            s->last_event_type = (control >> 10) & 63;
            s->last_completion = status >> 24;
            if (s->last_event_type == 33) {
                if (pointer != s->command_dma + s->completed * 16 || s->last_completion != 1) {
                    return XHCI_TEST_EVENT;
                }
                ++s->completed;
            } else if (s->last_event_type != 34 || !(pointer >> 24 & 255) || (pointer >> 24 & 255) > ports) {
                return XHCI_TEST_EVENT;
            }
            if (++*consumed >= XHCI_RING_TRBS) { return XHCI_TEST_EVENT; }
            if (!wr64(io, rt + 0x38, (s->event_dma + *consumed * 16) | 8)) { return XHCI_TEST_IO; }
        }
        if (!rd(io, op + 4, &s->last_status) || (s->last_status & ((1u << 2) | (1u << 12)))) { return XHCI_TEST_IO; }
        if (io->ticks(io->observer.context) - start >= io->hz * 2) { break; }
    }
    return s->completed == goal ? XHCI_TEST_OK : XHCI_TEST_TIMEOUT;
}
static enum xhci_test_result
run(const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s, struct usb_device_info *info,
    struct block_device *storage, const struct xhci_accessory *accessory, struct xhci_irq_probe *irq)
{
    if (!io || !m || !s || !io->observer.read32 || !io->write32 || !io->map_dma || !io->barrier || !io->ticks ||
        !io->hz || io->hz > UINT64_MAX / 2 || ((uintptr_t)m & 4095)) {
        return XHCI_TEST_ARGUMENT;
    }
    if (s->attempted) { return XHCI_TEST_USED; }
    *s = (struct xhci_test_state){0};
    struct xhci_snapshot snapshot;
    if (xhci_observe(&io->observer, &snapshot) != USB_PROBE_OK || !snapshot.address64 || !(snapshot.page_sizes & 1) ||
        (snapshot.command & 2)) {
        return XHCI_TEST_LAYOUT;
    }
    if (accessory && !accessory->persistent &&
        (!accessory->port || accessory->port > snapshot.ports ||
         snapshot.port[accessory->port - 1].protocol_major != 2 || !(snapshot.port[accessory->port - 1].status & 1))) {
        return XHCI_TEST_UNSUPPORTED;
    }
    if (storage) {
        enum xhci_test_result result = wait_storage_port(io, &snapshot);
        if (result != XHCI_TEST_OK) { return result; }
    }
    unsigned op = snapshot.cap_length;
    uint32_t hcs2, hcc, db, rt;
    if (!rd(io, 8, &hcs2) || !rd(io, 16, &hcc) || !rd(io, 20, &db) || !rd(io, 24, &rt)) { return XHCI_TEST_IO; }
    db &= ~3u;
    rt &= ~31u;
    uint32_t limit = io->observer.span < 0xc000 ? io->observer.span : 0xc000;
    if (rt > limit - 0x40 || db > limit - 4 || (rt < op + 0x400 + (unsigned)snapshot.ports * 16) ||
        (db < op + 0x400 + (unsigned)snapshot.ports * 16)) {
        return XHCI_TEST_LAYOUT;
    }
    if (irq && (irq->status != op + 4 || irq->iman != rt + 0x20)) { return XHCI_TEST_LAYOUT; }
    s->scratchpads = ((hcs2 >> 27) & 31) | ((hcs2 >> 21) & 31) << 5;
    if (s->scratchpads > XHCI_SCRATCHPADS) { return XHCI_TEST_LAYOUT; }
    uint32_t at = (hcc >> 16) * 4;
    for (unsigned count = 0; at && count < 64; ++count) {
        uint32_t value;
        if (!rd(io, at, &value)) { return XHCI_TEST_IO; }
        if ((value & 255) == 1 && (value & (1u << 16))) { return XHCI_TEST_LEGACY; }
        unsigned next = (value >> 8) & 255;
        at = next ? at + next * 4 : 0;
    }
    uint64_t dcbaa, erst, array, scratch[XHCI_SCRATCHPADS];
    if (!map(io, m->command, sizeof(m->command), 4096, &s->command_dma) ||
        !map(io, (const void *)m->event, sizeof(m->event), 4096, &s->event_dma) ||
        !map(io, m->dcbaa, sizeof(m->dcbaa), 64, &dcbaa) || !map(io, &m->erst, sizeof(m->erst), 64, &erst) ||
        !map(io, m->scratch_array, sizeof(m->scratch_array), 64, &array)) {
        return XHCI_TEST_DMA;
    }
    for (unsigned i = 0; i < s->scratchpads; ++i) {
        if (!map(io, m->scratch[i], 4096, 4096, &scratch[i])) { return XHCI_TEST_DMA; }
    }
    enum xhci_test_result r = wait_bits(io, op + 4, 1u << 11, 0);
    if (r != XHCI_TEST_OK) { return r; }
    s->attempted = true;
    s->phase = XHCI_HALT;
    if (!wr(io, op, snapshot.command & ~13u)) {
        r = XHCI_TEST_IO;
        goto stop;
    }
    r = wait_bits(io, op + 4, 1, 1);
    if (r != XHCI_TEST_OK) { goto stop; }
    s->phase = XHCI_RESET;
    if (!wr(io, op, 2)) {
        r = XHCI_TEST_IO;
        goto stop;
    }
    r = wait_bits(io, op, 2, 0);
    if (r != XHCI_TEST_OK) { goto stop; }
    r = wait_bits(io, op + 4, 1u << 11, 0);
    if (r != XHCI_TEST_OK) { goto stop; }
    /* New memory was never given to firmware; initialize only after quiescing. */
    s->phase = XHCI_SETUP;
    unsigned char *zero = (unsigned char *)m;
    for (size_t i = 0; i < sizeof(*m); ++i) { zero[i] = 0; }
    for (unsigned i = 0; i < s->scratchpads; ++i) { m->scratch_array[i] = scratch[i]; }
    if (s->scratchpads) { m->dcbaa[0] = array; }
    m->erst.base = s->event_dma;
    m->erst.size = XHCI_RING_TRBS;
    m->command[COMMAND_TRBS] =
        (struct xhci_trb){(uint32_t)s->command_dma, (uint32_t)(s->command_dma >> 32), 0, (TRB_LINK << 10) | 3};
    if (!irq) {
        for (unsigned i = 0; i < 4; ++i) { m->command[i].control = (TRB_NOOP << 10) | 1; }
    }
    bool drain = irq && irq->mode == XHCI_IRQ_DRAIN;
    if (drain) {
        irq->events = m->event;
        irq->command_dma = s->command_dma;
        irq->event_dma = s->event_dma;
    }
    io->barrier(io->observer.context);
    if (!wr(io, op + 0x38, snapshot.slots < 64 ? snapshot.slots : 64) || !wr64(io, op + 0x30, dcbaa) ||
        !wr64(io, op + 0x18, s->command_dma | 1) || !wr(io, rt + 0x20, 1) || !wr(io, rt + 0x24, 0) ||
        !wr(io, rt + 0x28, 1) || !wr64(io, rt + 0x30, erst) || !wr64(io, rt + 0x38, s->event_dma | 8) ||
        !wr(io, op + 4, 0x1c)) {
        r = XHCI_TEST_IO;
        goto stop;
    }
    s->phase = XHCI_START;
    io->barrier(io->observer.context);
    if ((irq && !wr(io, irq->iman, IMAN_ENABLE | IMAN_PENDING)) || !wr(io, op, CMD_RUN | (irq ? CMD_IRQ : 0))) {
        r = XHCI_TEST_IO;
        goto stop;
    }
    r = wait_bits(io, op + 4, 1, 0);
    if (r != XHCI_TEST_OK) { goto stop; }
    s->phase = XHCI_NOOP;
    unsigned consumed = 0;
    /* Publish one command at a time for recurring IRQ verification. */
    for (unsigned goal = irq ? 1 : 4; goal <= (drain ? XHCI_DRAIN_NOOPS : 4); ++goal) {
        if (irq) {
            unsigned index = (goal - 1) % COMMAND_TRBS, cycle = 1u ^ (((goal - 1) / COMMAND_TRBS) & 1u);
            if (drain && index == COMMAND_TRBS - 1) {
                *(volatile uint32_t *)&m->command[COMMAND_TRBS].control = (TRB_LINK << 10) | 2 | cycle;
            }
            *(volatile uint32_t *)&m->command[index].control = (TRB_NOOP << 10) | cycle;
            if (drain) { __atomic_store_n(&irq->submitted, goal, __ATOMIC_RELEASE); }
            io->barrier(io->observer.context);
        }
        if (!wr(io, db, 0)) {
            r = XHCI_TEST_IO;
            goto stop;
        }
        if (irq && !irq->wait(irq->context, goal)) {
            r = XHCI_TEST_IRQ;
            goto stop;
        }
        if (drain) {
            if (__atomic_load_n(&irq->retired, __ATOMIC_ACQUIRE) != goal) {
                r = XHCI_TEST_IRQ;
                goto stop;
            }
            s->completed = goal;
            s->worker_completed = goal;
            s->last_event_type = TRB_COMMAND_COMPLETE;
            s->last_completion = 1;
            s->last_pointer = s->command_dma + ((goal - 1) % COMMAND_TRBS) * sizeof(struct xhci_trb);
            continue;
        }
        r = consume_noops(io, m, s, op, rt, snapshot.ports, goal, &consumed);
        if (r != XHCI_TEST_OK) { goto stop; }
    }
    if (r == XHCI_TEST_OK && storage) {
        s->phase = XHCI_PORT;
        r = wait_storage_port(io, &snapshot);
    }
    if (r == XHCI_TEST_OK && info) { r = xhci_enumerate(io, m, s, &snapshot, &consumed, info, storage, accessory); }
    if (r == XHCI_TEST_OK && storage) {
        s->phase = XHCI_STORAGE_READY;
        return r;
    }
    if (r == XHCI_TEST_OK && accessory && accessory->persistent) {
        s->phase = XHCI_DONE;
        return r;
    }
stop:
    /* The caller must retain DMA memory if halt cannot be verified. */
    if (r == XHCI_TEST_OK) { s->phase = XHCI_STOP; }
    uint32_t command;
    if (rd(io, op, &command) && !(command & 2) && wr(io, op, command & ~13u)) {
        enum xhci_test_result stopped = wait_bits(io, op + 4, 1, 1);
        if (irq && stopped == XHCI_TEST_OK && (!rd(io, op, &command) || (command & (CMD_RUN | CMD_IRQ)))) {
            stopped = XHCI_TEST_IO;
        }
        s->halted = stopped == XHCI_TEST_OK;
        if (r == XHCI_TEST_OK && !s->halted) { r = stopped; }
    } else if (r == XHCI_TEST_OK) {
        r = XHCI_TEST_IO;
    }
    (void)rd(io, op + 4, &s->last_status);
    if (r == XHCI_TEST_OK) { s->phase = XHCI_DONE; }
    return r;
}
enum xhci_test_result
xhci_ring_test(const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s)
{ return run(io, m, s, NULL, NULL, NULL, NULL); }
enum xhci_test_result
xhci_ring_irq_test(struct xhci_irq_probe *irq, struct xhci_test_memory *m, struct xhci_test_state *s)
{ return irq && irq->wait ? run(&irq->io, m, s, NULL, NULL, NULL, irq) : XHCI_TEST_ARGUMENT; }
enum xhci_test_result xhci_device_test(
    const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s, struct usb_device_info *info)
{
    if (!info) { return XHCI_TEST_ARGUMENT; }
    *info = (struct usb_device_info){0};
    return run(io, m, s, info, NULL, NULL, NULL);
}
enum xhci_test_result xhci_accessory_test(
    const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s,
    const struct xhci_accessory *accessory)
{
    struct usb_device_info info = {0};
    if (!accessory || !io || io->hz > UINT64_MAX / 8) { return XHCI_TEST_ARGUMENT; }
    return run(io, m, s, &info, NULL, accessory, NULL);
}
enum xhci_test_result xhci_storage_start(
    const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s, struct usb_device_info *info,
    struct block_device *storage)
{
    if (!info || !storage) { return XHCI_TEST_ARGUMENT; }
    *info = (struct usb_device_info){0};
    return run(io, m, s, info, storage, NULL, NULL);
}
enum xhci_test_result
xhci_keyboard_start(const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s)
{
    const struct xhci_accessory keyboard = {.keyboard = true, .persistent = true};
    struct usb_device_info info = {0};
    return run(io, m, s, &info, NULL, &keyboard, NULL);
}
const char *xhci_test_error(enum xhci_test_result r)
{
    switch (r) {
        case XHCI_TEST_OK: return "PASS: four xHCI No-op completions matched; controller halted.";
        case XHCI_TEST_ARGUMENT: return "invalid test arguments";
        case XHCI_TEST_LAYOUT: return "unsupported controller layout, page size or scratchpad count";
        case XHCI_TEST_DMA: return "DMA mapping/alignment rejected";
        case XHCI_TEST_TIMEOUT: return "controller/event timeout";
        case XHCI_TEST_IO: return "controller register or hardware error";
        case XHCI_TEST_EVENT: return "unexpected event, completion code or command pointer";
        case XHCI_TEST_USED: return "test already attempted; reboot before another attempt";
        case XHCI_TEST_UNSUPPORTED: return "unsupported USB device, speed, descriptor or topology";
        case XHCI_TEST_STALL: return "USB endpoint stalled";
        case XHCI_TEST_NO_BOT: return "no supported USB BOT storage";
        case XHCI_TEST_NO_PORT: return "no connected full/high-speed USB2 or SuperSpeed USB3 root port";
        case XHCI_TEST_IRQ: return "xHCI worker interrupt missing or unacknowledged";
        default: return "BIOS ownership present; no takeover attempted";
    }
}
