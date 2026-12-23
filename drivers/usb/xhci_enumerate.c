/* USB2 with at most two external hub tiers and one outstanding control request. Each
 * command/transfer and its recovery retain bounded waits and exact matching. */
#include "xhci_test.h"
#include "usb_bot.h"
#include "console.h"
#include "fb_desktop.h"
#include "media.h"
_Static_assert(
    offsetof(struct xhci_test_memory, bulk_in) - offsetof(struct xhci_test_memory, data) == 4096,
    "Keyboard transfers must fit in the xHCI DMA allocation's alignment gap");
struct session {
    const struct xhci_test_io *io;
    struct xhci_test_memory *m;
    struct xhci_test_state *s;
    const struct xhci_snapshot *snapshot;
    unsigned op, rt, db, command, ep, *event;
    unsigned command_cycle, ep_cycle, command_wraps, ep_wraps;
    volatile unsigned char *output_context;
    struct xhci_trb *control_ring;
    unsigned control_trbs;
    uint64_t transfer_wait;
    bool discarding_slot;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    bool worker_events;
#endif
    uint64_t input, output, ep0, data;
    uint8_t slot;
};
struct completion {
    uint64_t address;
    uint32_t status, control;
    unsigned kind;
};
static bool hid_event(const struct session *, const struct completion *);
static void report_route(unsigned route);
static bool rd(struct session *t, unsigned offset, uint32_t *value)
{
    return offset <= t->io->observer.span - 4 && t->io->observer.read32(t->io->observer.context, offset, value) &&
        *value != UINT32_MAX;
}
static bool wr(struct session *t, unsigned offset, uint32_t value)
{ return offset <= t->io->observer.span - 4 && t->io->write32(t->io->observer.context, offset, value); }
static bool wr64(struct session *t, unsigned offset, uint64_t value)
{ return wr(t, offset, (uint32_t)value) && wr(t, offset + 4, (uint32_t)(value >> 32)); }
static void sync(struct session *t) { t->io->barrier(t->io->observer.context); }
static bool map(struct session *t, const void *p, size_t n, uint64_t *dma)
{ return t->io->map_dma(t->io->observer.context, p, n, dma) && !(*dma & 63) && n - 1 <= UINT64_MAX - *dma; }
static bool read_event(struct session *t, unsigned cursor, struct xhci_trb *event)
{
    unsigned index = cursor % XHCI_RING_TRBS, cycle = 1 ^ ((cursor / XHCI_RING_TRBS) & 1);
    const volatile struct xhci_trb *entry = &t->m->event[index];
    uint32_t control = entry->control;
    if ((control & 1) != cycle) { return false; }
    sync(t);
    *event = (struct xhci_trb){entry->parameter_lo, entry->parameter_hi, entry->status, control};
    return true;
}
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
enum {
    STORAGE_IRQ_QUEUE = 8,
    CMD_RUN = 1,
    CMD_RESET = 2,
    CMD_IRQ = 4,
    STS_EVENT_IRQ = 8,
    STS_UNUSABLE = 1 | (1u << 2) | (1u << 11) | (1u << 12),
    IMAN_PENDING = 1,
    IMAN_ENABLE = 2,
    ERDP_BUSY = 8
};
/* The ISR owns head and cursor. The boot CPU owns tail and retains the
 * command and transfer validation in event_for(). */
static struct storage_irq_queue {
    struct xhci_trb queue[STORAGE_IRQ_QUEUE];
    unsigned head, tail, cursor;
    bool failed;
} storage_irq;
static int take_worker_event(struct xhci_trb *event)
{
    if (__atomic_load_n(&storage_irq.failed, __ATOMIC_ACQUIRE)) { return -1; }
    unsigned tail = __atomic_load_n(&storage_irq.tail, __ATOMIC_RELAXED);
    if (tail == __atomic_load_n(&storage_irq.head, __ATOMIC_ACQUIRE)) { return 0; }
    *event = storage_irq.queue[tail % STORAGE_IRQ_QUEUE];
    __atomic_store_n(&storage_irq.tail, tail + 1, __ATOMIC_RELEASE);
    return 1;
}
#endif
/* 0 = empty, 1 = consumed, -1 = acknowledgement failed. */
static int take_event(struct session *t, struct completion *value)
{
    struct xhci_trb entry;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (t->worker_events) {
        int ready = take_worker_event(&entry);
        if (ready <= 0) { return ready; }
    } else
#endif
        if (!read_event(t, *t->event, &entry)) {
        return 0;
    }
    *value = (struct completion){
        (uint64_t)entry.parameter_hi << 32 | entry.parameter_lo, entry.status, entry.control,
        (entry.control >> 10) & 63};
    t->s->last_event_type = value->kind;
    t->s->last_completion = value->status >> 24;
    t->s->last_pointer = value->address;
    ++*t->event;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (t->worker_events) { return 1; }
#endif
    return wr64(t, t->rt + 0x38, (t->s->event_dma + (*t->event % XHCI_RING_TRBS) * 16) | 8) ? 1 : -1;
}
static enum xhci_test_result event_for(
    struct session *t, unsigned type, uint64_t pointer, unsigned endpoint, bool short_ok, uint32_t *result,
    uint32_t *transfer_status)
{
    uint64_t start = t->io->ticks(t->io->observer.context);
    uint64_t wait = t->transfer_wait ? t->transfer_wait : t->io->hz * 2;
    /* Preserve a finite polling limit even if the counter stops. Long
     * operations need a proportionately larger polling allowance. */
    unsigned spin_limit = wait > t->io->hz * 2 ? 300000000u : 20000000u;
    for (unsigned spin = 0; spin < spin_limit; ++spin) {
        struct completion entry;
        int ready = take_event(t, &entry);
        if (ready < 0) { return XHCI_TEST_IO; }
        if (ready) {
            if (hid_event(t, &entry)) { continue; }
            uint64_t address = entry.address;
            uint32_t status = entry.status, control = entry.control;
            unsigned code = status >> 24, kind = entry.kind;
            if (kind == type) {
                if (address != pointer ||
                    (type == 32 && (((control >> 16) & 31) != endpoint || (control >> 24) != t->slot)) ||
                    (type == 33 && t->slot && (control >> 24) != endpoint)) {
                    return XHCI_TEST_EVENT;
                }
                if (transfer_status) { *transfer_status = status; }
                if (type == 32 && code == 6) { return XHCI_TEST_STALL; }
                if (code != 1 && !(short_ok && code == 13)) { return XHCI_TEST_EVENT; }
                if (result) { *result = control; }
                return XHCI_TEST_OK;
            }
            if (t->discarding_slot && kind == 32 && (control >> 24) == t->slot) { continue; }
            if (kind != 34 || !(address >> 24 & 255) || (address >> 24 & 255) > t->snapshot->ports) {
                return XHCI_TEST_EVENT;
            }
        }
        if (!rd(t, t->op + 4, &t->s->last_status)) { return XHCI_TEST_IO; }
        if (t->s->last_status & ((1u << 2) | (1u << 12))) { return XHCI_TEST_IO; }
        if (t->io->ticks(t->io->observer.context) - start >= wait) { break; }
    }
    return XHCI_TEST_TIMEOUT;
}
static enum xhci_test_result event(struct session *t, unsigned type, uint64_t pointer, uint32_t *result)
{ return event_for(t, type, pointer, 1, false, result, NULL); }
/* Publish ownership last: the device may poll the next TRB before a doorbell.
 * A segment is reused only after the previous synchronous TD completed. */
static void publish(struct session *t, struct xhci_trb *p, struct xhci_trb value)
{
    p->parameter_lo = value.parameter_lo;
    p->parameter_hi = value.parameter_hi;
    p->status = value.status;
    sync(t);
    ((volatile struct xhci_trb *)p)->control = value.control;
}
static void reserve_ring(
    struct session *t, struct xhci_trb *ring, uint64_t dma, unsigned *index, unsigned *cycle, unsigned *wraps,
    unsigned needed, unsigned count)
{
    if (*index + needed <= count - 1) { return; }
    /* Keep a control TD contiguous. Unused tail entries are Transfer No-ops;
     * the single Link TRB stays at the end of the segment (xHCI 6.4.4.1). */
    while (*index < count - 1) { publish(t, &ring[(*index)++], (struct xhci_trb){0, 0, 0, (8u << 10) | *cycle}); }
    publish(t, &ring[count - 1], (struct xhci_trb){(uint32_t)dma, (uint32_t)(dma >> 32), 0, (6u << 10) | 2 | *cycle});
    *index = 0;
    *cycle ^= 1;
    ++*wraps;
}
static enum xhci_test_result
command(struct session *t, unsigned type, uint64_t pointer, uint32_t extra, uint32_t *result)
{
    reserve_ring(
        t, t->m->command, t->s->command_dma, &t->command, &t->command_cycle, &t->command_wraps, 1, XHCI_RING_TRBS);
    unsigned at = t->command++;
    publish(
        t, &t->m->command[at],
        (struct xhci_trb){(uint32_t)pointer, (uint32_t)(pointer >> 32), 0, (type << 10) | extra | t->command_cycle});
    sync(t);
    if (!wr(t, t->db, 0)) { return XHCI_TEST_IO; }
    return event_for(t, 33, t->s->command_dma + at * 16, type == 23 ? 0 : t->slot, false, result, NULL);
}
static enum xhci_test_result request_index(
    struct session *t, unsigned request_type, unsigned request_number, unsigned value, unsigned index, unsigned n)
{
    unsigned stages = n ? 3 : 2;
    if (n > 512 || (n && !(request_type & 0x80))) { return XHCI_TEST_ARGUMENT; }
    struct xhci_trb *ring = t->control_ring;
    reserve_ring(t, ring, t->ep0, &t->ep, &t->ep_cycle, &t->ep_wraps, stages, t->control_trbs);
    for (unsigned i = 0; i < n; ++i) { t->m->data[i] = 0; }
    unsigned at = t->ep;
    t->ep += stages;
    t->s->usb_requests = true;
    /* Queue the tail before publishing Setup, which makes the whole TD live. */
    publish(
        t, &ring[at + stages - 1],
        (struct xhci_trb){0, 0, 0, (4u << 10) | (1u << 5) | (n ? 0 : 1u << 16) | t->ep_cycle});
    if (n) {
        publish(
            t, &ring[at + 1],
            (struct xhci_trb){(uint32_t)t->data, (uint32_t)(t->data >> 32), n, (3u << 10) | (1u << 16) | t->ep_cycle});
    }
    publish(
        t, &ring[at],
        (struct xhci_trb){
            request_type | (request_number << 8) | (value << 16), (n << 16) | index, 8,
            (2u << 10) | (1u << 6) | (n ? 3u << 16 : 0) | t->ep_cycle});
    sync(t);
    if (!wr(t, t->db + t->slot * 4, 1)) { return XHCI_TEST_IO; }
    return event(t, 32, t->ep0 + (at + stages - 1) * 16, NULL);
}
static enum xhci_test_result request(struct session *t, unsigned type, unsigned number, unsigned value, unsigned n)
{ return request_index(t, type, number, value, 0, n); }
static enum xhci_test_result control(struct session *t, unsigned descriptor, unsigned n)
{ return n ? request(t, 0x80, 6, descriptor << 8, n) : XHCI_TEST_ARGUMENT; }
static void put32(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(value >> (i * 8)); }
}
static void clear_input(struct session *t)
{
    for (unsigned i = 0; i < sizeof(t->m->input); ++i) { t->m->input[i] = 0; }
}
struct pipe {
    struct xhci_trb *ring;
    uint64_t dma;
    unsigned endpoint, index, cycle, wraps;
};
static struct {
    struct session t;
    struct xhci_test_io io;
    struct xhci_snapshot snapshot;
    struct usb_device_info info;
    struct usb_bot bot;
    struct pipe in, out;
    uint64_t cbw, csw;
    unsigned events, clears;
    bool online, hid_blocked, keyboard_only;
} disk = {.bot = {.error = BLOCK_NOT_READY}};

static struct usb_hub {
    struct session control;
    struct usb2_hub descriptor;
    unsigned root, route, speed;
} hub, nested;

enum { MOUSE_QUEUE = 16, KEY_QUEUE = 256, KEY_BITMAP_KEYS = 220 };
struct hid_endpoint {
    struct usb_device_info identity;
    struct usb_mouse_layout mouse_layout;
    struct usb_keyboard_layout keyboard_layout;
    unsigned slot, port, hub_port, endpoint, index, cycle, wraps, selected, seen, seen_hub[2], transfer_bytes;
    uint64_t ring_dma, report_dma, expected, next_scan;
    struct xhci_trb *ring;
    unsigned char *report;
    bool enabled, failed, closing, report_protocol;
};
static struct hid_endpoint keyboard, mouse;
static struct {
    unsigned read, queued;
    unsigned char previous[32];
    uint16_t input[KEY_QUEUE];
    bool caps;
} keys;
static struct {
    struct usb_pointer_event events[MOUSE_QUEUE];
    unsigned read, queued, wheel_events;
} pointer;

static int key_character(unsigned usage, unsigned modifiers)
{
    bool shift = (modifiers & 0x22) != 0, ctrl = (modifiers & 0x11) != 0;
    if (shift && ctrl && !(modifiers & 0xcc)) {
        if (usage == 15) { return DESKTOP_LOCK; }
        if (usage == 9) { return DESKTOP_FILES; }
        if (usage == 23) { return DESKTOP_CONTROL; }
        if (usage == 29) { return DESKTOP_SCALE; }
    }
    if ((modifiers & 0x44) && !(modifiers & 0xbb) && usage >= 58 && usage <= 61) {
        return CONSOLE_KEY_VT1 + (int)usage - 58;
    }
    if (modifiers & 0xcc) { return -1; }
    if (usage >= 4 && usage <= 29) {
        if (ctrl) { return (int)usage - 3; }
        return (shift != keys.caps ? 'A' : 'a') + (int)usage - 4;
    }
    if (ctrl) { return -1; }
    if (usage >= 30 && usage <= 39) { return (shift ? "!@#$%^&*()" : "1234567890")[usage - 30]; }
    if (usage >= 40 && usage <= 56) {
        static const unsigned char plain[] = {13,   27, 8,   9,    ' ', '-', '=', '[', ']',
                                              '\\', 0,  ';', '\'', '`', ',', '.', '/'};
        static const unsigned char upper[] = {13,  27, 8,   9,   ' ', '_', '+', '{', '}',
                                              '|', 0,  ':', '"', '~', '<', '>', '?'};
        return (shift ? upper : plain)[usage - 40];
    }
    switch (usage) {
        case 74: return CONSOLE_KEY_HOME;
        case 75: return CONSOLE_KEY_PAGE_UP;
        case 76: return CONSOLE_KEY_DELETE;
        case 77: return CONSOLE_KEY_END;
        case 78: return CONSOLE_KEY_PAGE_DOWN;
        case 79: return CONSOLE_KEY_RIGHT;
        case 80: return CONSOLE_KEY_LEFT;
        case 81: return CONSOLE_KEY_DOWN;
        case 82: return CONSOLE_KEY_UP;
    }
    return -1;
}

static void key_press(unsigned usage, unsigned modifiers)
{
    if (usage == 57) {
        keys.caps = !keys.caps;
        return;
    }
    int c = key_character(usage, modifiers);
    if (c > 0 && keys.queued < KEY_QUEUE) { keys.input[(keys.read + keys.queued++) % KEY_QUEUE] = (uint16_t)c; }
}

static void key_report(const unsigned char *report)
{
    if (report[1]) { return; }
    for (unsigned i = 2; i < 8; ++i) {
        if (report[i] && report[i] < 4) { return; }
    }
    unsigned char next[32] = {0};
    for (unsigned i = 2; i < 8; ++i) {
        unsigned usage = report[i];
        if (!usage) { continue; }
        unsigned mask = 1u << (usage % 8), index = usage / 8;
        if (!((keys.previous[index] | next[index]) & mask)) { key_press(usage, report[0]); }
        next[index] |= (unsigned char)mask;
    }
    for (unsigned i = 0; i < 32; ++i) { keys.previous[i] = next[i]; }
}

static void key_bitmap_report(const unsigned char *report, size_t bytes)
{
    unsigned char next[32];
    if (!usb_decode_keyboard_report(&keyboard.keyboard_layout, report, bytes, next)) { return; }
    for (unsigned usage = 4; usage < 224; ++usage) {
        unsigned mask = 1u << (usage % 8), index = usage / 8;
        if ((next[index] & mask) && !(keys.previous[index] & mask)) { key_press(usage, next[28]); }
    }
    for (unsigned i = 0; i < 32; ++i) { keys.previous[i] = next[i]; }
}

static bool hid_event(const struct session *t, const struct completion *entry)
{
    if (t->m != disk.t.m || entry->kind != 32) { return false; }
    unsigned slot = entry->control >> 24, endpoint = (entry->control >> 16) & 31;
    struct hid_endpoint *hid = slot == mouse.slot ? &mouse : &keyboard;
    if (!hid->slot || slot != hid->slot || endpoint != hid->endpoint) { return false; }
    unsigned code = entry->status >> 24, residue = entry->status & 0xffffff;
    if (!hid->closing) {
        if (!hid->expected || hid->expected != entry->address || (code != 1 && code != 13) ||
            residue > hid->transfer_bytes) {
            hid->failed = true;
        } else if (hid == &keyboard) {
            if (hid->report_protocol) {
                key_bitmap_report(hid->report, hid->transfer_bytes - residue);
            } else if (!residue) {
                key_report(hid->report);
            }
        } else {
            struct usb_pointer_event event;
            size_t bytes = hid->transfer_bytes - residue;
            bool decoded = hid->report_protocol
                ? usb_decode_mouse_report(&hid->mouse_layout, hid->report, bytes, &event)
                : usb_decode_boot_mouse(hid->report, bytes, &event);
            if (pointer.queued < MOUSE_QUEUE && decoded) {
                if (event.wheel) { ++pointer.wheel_events; }
                pointer.events[(pointer.read + pointer.queued++) % MOUSE_QUEUE] = event;
            }
        }
    }
    hid->expected = 0;
    return true;
}

static struct {
    struct usb_device_info device;
    uintptr_t controller;
    unsigned length;
    unsigned char descriptor[USB_CONFIGURATION_MAX];
} inventory;

void xhci_storage_ports(void)
{
    if (!disk.online || !disk.bot.ready) {
        console_write("USB ports unavailable. Start USB storage first.\n");
        return;
    }
    struct xhci_snapshot snapshot;
    enum usb_probe_result result = xhci_observe(&disk.io.observer, &snapshot);
    if (result != USB_PROBE_OK || snapshot.ports != disk.snapshot.ports || snapshot.cap_length != disk.t.op) {
        console_write("USB port snapshot unavailable.\n");
        return;
    }
    xhci_report_ports(&disk.io.observer, &snapshot);
}

unsigned xhci_storage_port(uintptr_t controller)
{ return disk.t.s && (uintptr_t)disk.io.observer.context == controller ? disk.info.port : 0; }

void xhci_report_ports(const struct xhci_observer *io, const struct xhci_snapshot *snapshot)
{
    unsigned storage = xhci_storage_port((uintptr_t)io->context);
    console_write("USB root ports controller=");
    console_hex((uintptr_t)io->context);
    console_write("\n");
    for (unsigned i = 0; i < snapshot->ports; ++i) {
        const struct usb_port_snapshot *port = &snapshot->port[i];
        uint32_t status = port->status;
        console_write("USB root port=");
        console_u64(i + 1);
        console_write(" protocol=");
        console_u64(port->protocol_major);
        console_write(status & 1 ? " present=yes" : " present=no");
        console_write(status & 2 ? " enabled=yes" : " enabled=no");
        console_write(status & (1u << 17) ? " connect_change=yes" : " connect_change=no");
        console_write(" PORTSC=");
        console_hex(status);
        console_write(i + 1 == storage ? " owner=usb-bot\n" : " owner=none\n");
    }
}

static void report_configuration(const unsigned char *config, unsigned length, const struct usb_device_info *device)
{
#if !__STDC_HOSTED__
    struct media_uac1_info audio;
    if (media_uac1_parse(config, length, &audio) && audio.has_playback) {
        console_write("USB UAC1 playback interface=");
        console_u64(audio.as_out_interface);
        console_write(" alt=");
        console_u64(audio.out_alternate);
        console_write(" endpoint=");
        console_hex(audio.out_endpoint);
        console_write(" rate=");
        console_u64(audio.out_sample_rate);
        console_write(" channels=");
        console_u64(audio.out_channels);
        console_write(" bits=");
        console_u64(audio.out_bits);
        console_write("\n");
    }
#endif
    console_write("USB configuration=");
    console_u64(config[5]);
    console_write(" interfaces=");
    console_u64(config[4]);
    console_write(" descriptor_bytes=");
    console_u64(length);
    console_write("\n");
    for (unsigned at = 9; at < length; at += config[at]) {
        const unsigned char *d = config + at;
        if (d[1] == 4) {
            console_write("USB interface=");
            console_u64(d[2]);
            console_write(" alt=");
            console_u64(d[3]);
            console_write(" class=");
            console_hex(d[5]);
            console_write(" subclass=");
            console_hex(d[6]);
            console_write(" protocol=");
            console_hex(d[7]);
            console_write(" endpoints=");
            console_u64(d[4]);
            if (device->configured && !d[3] && d[2] == device->interface_number) { console_write(" driver=usb-bot"); }
            if (d[5] == 3 && d[6] == 1 && d[7] == 1) { console_write(" kind=hid-boot-keyboard"); }
            if (d[5] == 3 && d[6] == 1 && d[7] == 2) { console_write(" kind=hid-boot-mouse"); }
            if (d[5] == 9) { console_write(" kind=hub"); }
            console_write("\n");
        } else if (d[1] == 5) {
            static const char *const transfer[] = {"control", "isochronous", "bulk", "interrupt"};
            console_write("  endpoint=");
            console_hex(d[2]);
            console_write(d[2] & 0x80 ? " direction=in" : " direction=out");
            console_write(" type=");
            console_write(transfer[d[3] & 3]);
            console_write(" max_packet=");
            console_u64(d[4] | (unsigned)(d[5] & 7) << 8);
            console_write(" bInterval=");
            console_u64(d[6]);
            console_write("\n");
        }
    }
}

void xhci_device_inventory(void)
{
    if (!inventory.length) {
        console_write("USB inventory empty. Initialize storage or enumerate a device first.\n");
        return;
    }
    const struct usb_device_info *device = &inventory.device;
    const char *state =
        device->configured ? (disk.online && disk.bot.ready ? "storage-ready" : "storage-offline") : "descriptors-only";
    console_write("USB cached device controller=");
    console_hex(inventory.controller);
    console_write(" port=");
    console_u64(device->port);
    report_route(device->hub_route);
    console_write(" interfaces=");
    console_u64(device->interfaces);
    console_write(" slot=");
    console_u64(device->slot);
    console_write(" VID=");
    console_hex(device->vendor);
    console_write(" PID=");
    console_hex(device->product);
    console_write(" speed_id=");
    console_u64(device->speed);
    console_write(" state=");
    console_write(state);
    if (device->configured) {
        console_write(" sectors=");
        console_u64(disk.bot.sectors);
    }
    if (device->uas_advertised) { console_write(" UAS=advertised"); }
    console_write("\n");
    report_configuration(inventory.descriptor, inventory.length, device);
}
static void next_pipe(struct session *t, struct pipe *p)
{
    if (p->index == XHCI_RING_TRBS - 1) {
        p->ring[p->index].control = (6u << 10) | 2 | p->cycle;
        sync(t);
        p->index = 0;
        p->cycle ^= 1;
        ++p->wraps;
    }
}
static enum block_result stop_storage(void)
{
    disk.online = false;
    disk.bot.ready = false;
    uint32_t value;
    struct session *t = &disk.t;
    if (!rd(t, t->op, &value) || !wr(t, t->op, value & ~13u)) { return BLOCK_IO; }
    uint64_t start = t->io->ticks(t->io->observer.context);
    for (unsigned spin = 0; spin < 20000000; ++spin) {
        if (!rd(t, t->op + 4, &value)) { return BLOCK_IO; }
        if (value & 1) {
            t->s->halted = true;
            return BLOCK_OK;
        }
        if (t->io->ticks(t->io->observer.context) - start >= t->io->hz * 2) { break; }
    }
    return BLOCK_TIMEOUT;
}
enum block_result xhci_storage_quiesce(void) { return !disk.t.s || disk.t.s->halted ? BLOCK_OK : stop_storage(); }
bool xhci_storage_disconnected(void)
{
    uint32_t status;
    return disk.t.s && disk.info.port && rd(&disk.t, disk.t.op + 0x400 + (disk.info.port - 1) * 16, &status) &&
        !(status & 1);
}
void xhci_storage_forget(void)
{
    /* The caller has stopped the controller and retired every DMA buffer. */
    disk.online = disk.bot.ready = false;
    disk.hid_blocked = false;
    disk.keyboard_only = false;
    disk.t.s = NULL;
    disk.bot.error = BLOCK_NOT_READY;
    keyboard = (struct hid_endpoint){0};
    mouse = (struct hid_endpoint){0};
    keys.read = keys.queued = 0;
    keys.caps = false;
    for (unsigned i = 0; i < 32; ++i) { keys.previous[i] = 0; }
    pointer.read = pointer.queued = 0;
    inventory.length = 0;
}
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static uint64_t storage_dequeue(const struct session *t, unsigned cursor)
{ return t->s->event_dma + (cursor % XHCI_RING_TRBS) * sizeof(struct xhci_trb); }

static bool storage_ring_idle(struct session *t, unsigned cursor)
{
    uint64_t expected = storage_dequeue(t, cursor);
    uint32_t low, high;
    struct xhci_trb entry;
    return rd(t, t->rt + 0x38, &low) && low == (uint32_t)expected && rd(t, t->rt + 0x3c, &high) &&
        high == (uint32_t)(expected >> 32) && !read_event(t, cursor, &entry);
}

bool xhci_storage_irq_prepare(uintptr_t base)
{
    struct session *t = &disk.t;
    uint32_t command, status, iman;
    if (!disk.online || !disk.bot.ready || disk.hid_blocked || keyboard.enabled || keyboard.slot || mouse.enabled ||
        mouse.slot || t->worker_events || (uintptr_t)t->io->observer.context != base || (t->s->event_dma & 4095) ||
        !rd(t, t->op, &command) || (command & (CMD_RUN | CMD_RESET | CMD_IRQ)) != CMD_RUN ||
        !rd(t, t->op + 4, &status) || (status & STS_UNUSABLE) || !rd(t, t->rt + 0x20, &iman) || (iman & IMAN_ENABLE) ||
        !storage_ring_idle(t, disk.events)) {
        return false;
    }
    storage_irq = (struct storage_irq_queue){.cursor = disk.events};
    return true;
}

bool xhci_storage_irq_enable(void)
{
    struct session *t = &disk.t;
    uint32_t command, iman, status;
    t->worker_events = true;
    return rd(t, t->op, &command) && wr(t, t->op + 4, STS_EVENT_IRQ) &&
        wr(t, t->rt + 0x20, IMAN_ENABLE | IMAN_PENDING) && rd(t, t->rt + 0x20, &iman) &&
        (iman & (IMAN_ENABLE | IMAN_PENDING)) == IMAN_ENABLE && rd(t, t->op + 4, &status) &&
        !(status & (STS_EVENT_IRQ | STS_UNUSABLE)) && wr(t, t->op, command | CMD_IRQ) && rd(t, t->op, &command) &&
        (command & CMD_IRQ);
}

bool xhci_storage_irq_disable(void)
{
    struct session *t = &disk.t;
    uint32_t command, iman;
    if (!t->worker_events) { return true; }
    bool global =
        rd(t, t->op, &command) && wr(t, t->op, command & ~CMD_IRQ) && rd(t, t->op, &command) && !(command & CMD_IRQ);
    bool local =
        wr(t, t->rt + 0x20, IMAN_PENDING) && rd(t, t->rt + 0x20, &iman) && !(iman & (IMAN_ENABLE | IMAN_PENDING));
    return global && local;
}

/* Called after the worker route is unbound. */
bool xhci_storage_irq_finish(unsigned *events)
{
    struct session *t = &disk.t;
    uint32_t command, iman;
    *events = storage_irq.tail;
    if (!t->worker_events) { return true; }
    t->worker_events = false;
    return !storage_irq.failed && storage_irq.head == storage_irq.tail && storage_irq.cursor == disk.events &&
        rd(t, t->op, &command) && !(command & CMD_IRQ) && rd(t, t->rt + 0x20, &iman) &&
        !(iman & (IMAN_ENABLE | IMAN_PENDING)) && storage_ring_idle(t, disk.events);
}

bool xhci_storage_irq_ack(void *unused)
{
    (void)unused;
    struct session *t = &disk.t;
    uint32_t status, iman, erdp;
    if (!rd(t, t->op + 4, &status) || !(status & STS_EVENT_IRQ) || (status & STS_UNUSABLE) ||
        !rd(t, t->rt + 0x20, &iman) || !(iman & IMAN_ENABLE) || !rd(t, t->rt + 0x38, &erdp) || !(erdp & ERDP_BUSY) ||
        (erdp & ~15u) != (uint32_t)storage_dequeue(t, storage_irq.cursor)) {
        goto fail;
    }
    unsigned head = __atomic_load_n(&storage_irq.head, __ATOMIC_RELAXED);
    unsigned tail = __atomic_load_n(&storage_irq.tail, __ATOMIC_ACQUIRE);
    unsigned cursor = storage_irq.cursor, ready = 0;
    struct xhci_trb entry;
    while (read_event(t, cursor, &entry)) {
        if (head + ready - tail == STORAGE_IRQ_QUEUE) { goto fail; }
        storage_irq.queue[(head + ready) % STORAGE_IRQ_QUEUE] = entry;
        ++cursor;
        ++ready;
    }
    uint32_t next = (uint32_t)storage_dequeue(t, cursor);
    /* The aligned event ring stays within one 4 KiB page. Only the low
     * pointer changes. The same write clears EHB and can notify more work. */
    if (!ready || !wr(t, t->op + 4, STS_EVENT_IRQ) ||
        ((iman & IMAN_PENDING) && !wr(t, t->rt + 0x20, IMAN_ENABLE | IMAN_PENDING)) ||
        !wr(t, t->rt + 0x38, next | ERDP_BUSY) || !rd(t, t->rt + 0x38, &erdp) || (erdp & ~15u) != next) {
        goto fail;
    }
    storage_irq.cursor = cursor;
    __atomic_store_n(&storage_irq.head, head + ready, __ATOMIC_RELEASE);
    return true;
fail:
    __atomic_store_n(&storage_irq.failed, true, __ATOMIC_RELEASE);
    return false;
}
#endif
static enum block_result bulk(void *context, bool input, void *data, unsigned length, unsigned *actual)
{
    (void)context;
    if (!disk.online) { return BLOCK_NOT_READY; }
    if (!data || !actual || !length || length > sizeof(disk.t.m->data) || (!input && length != 31 && length % 512)) {
        return BLOCK_ARGUMENT;
    }
    *actual = 0;
    struct session *t = &disk.t;
    struct pipe *p = input ? &disk.in : &disk.out;
    unsigned char *buffer = input ? (length == 13 ? t->m->csw : t->m->data) : (length == 31 ? t->m->cbw : t->m->data);
    uint64_t dma = input ? (length == 13 ? disk.csw : t->data) : (length == 31 ? disk.cbw : t->data);
    for (unsigned i = 0; i < length; ++i) { buffer[i] = input ? 0 : ((const unsigned char *)data)[i]; }
    next_pipe(t, p);
    unsigned at = p->index++;
    publish(
        t, &p->ring[at],
        (struct xhci_trb){
            (uint32_t)dma, (uint32_t)(dma >> 32), length, (1u << 10) | (1u << 5) | (input ? 1u << 2 : 0) | p->cycle});
    sync(t);
    if (!wr(t, t->db + t->slot * 4, p->endpoint)) {
        stop_storage();
        return BLOCK_IO;
    }
    uint32_t status = 0;
    /* SYNCHRONIZE CACHE may wait for the backing device to commit dirty
     * sectors, especially with sparse images on a busy host. Its status
     * stage has a longer deadline; ordinary transfers retain theirs. */
    bool flush_status = input && length == 13 && disk.bot.trace.opcode == 0x35 && disk.bot.trace.stage == 3;
    if (flush_status) { t->transfer_wait = t->io->hz * 30; }
    enum xhci_test_result r = event_for(t, 32, p->dma + at * 16, p->endpoint, input, NULL, &status);
    if (flush_status) { t->transfer_wait = 0; }
    /* A validated STALL completion halts this endpoint, not the controller.
     * BOT decides whether it is a recoverable data/status stall. No replay. */
    if (r == XHCI_TEST_STALL) { return BLOCK_STALL; }
    if (r != XHCI_TEST_OK || (status & 0xffffff) > length) {
        stop_storage();
        return r == XHCI_TEST_TIMEOUT ? BLOCK_TIMEOUT : BLOCK_IO;
    }
    *actual = length - (status & 0xffffff);
    if (input) {
        for (unsigned i = 0; i < *actual; ++i) { ((unsigned char *)data)[i] = buffer[i]; }
    }
    return BLOCK_OK;
}
static enum block_result clear_halt(void *context, bool input)
{
    (void)context;
    if (!disk.online) { return BLOCK_NOT_READY; }
    struct session *t = &disk.t;
    struct pipe *p = input ? &disk.in : &disk.out;
    uint32_t target = ((uint32_t)t->slot << 24) | (p->endpoint << 16);
    /* xHCI 4.6.8: reset host endpoint (TSP=0), clear device ENDPOINT_HALT,
     * then move dequeue past the stalled TD. No request is resubmitted. */
    enum xhci_test_result r = command(t, 14, 0, target, NULL);
    if (r == XHCI_TEST_OK) { r = request_index(t, 2, 1, 0, input ? disk.info.bulk_in : disk.info.bulk_out, 0); }
    if (r == XHCI_TEST_OK) {
        next_pipe(t, p);
        r = command(t, 16, (p->dma + p->index * 16) | p->cycle, target, NULL);
    }
    if (r != XHCI_TEST_OK) {
        stop_storage();
        return r == XHCI_TEST_TIMEOUT ? BLOCK_TIMEOUT : BLOCK_IO;
    }
    ++disk.clears;
    return BLOCK_OK;
}
static enum block_result read_disk_batch(void *context, uint64_t lba, unsigned char *sector, unsigned count)
{
    (void)context;
    enum block_result r = usb_bot_read_batch(&disk.bot, lba, sector, count);
    if (r != BLOCK_OK && r != BLOCK_ARGUMENT && r != BLOCK_RANGE && disk.online) { stop_storage(); }
    return r;
}
static enum block_result read_disk(void *context, uint64_t lba, unsigned char *sector)
{ return read_disk_batch(context, lba, sector, 1); }
static enum block_result write_disk_batch(void *context, uint64_t lba, const unsigned char *sector, unsigned count)
{
    (void)context;
    enum block_result r = usb_bot_write_batch(&disk.bot, lba, sector, count);
    if (r != BLOCK_OK && r != BLOCK_ARGUMENT && r != BLOCK_RANGE && disk.online) { stop_storage(); }
    return r;
}
static enum block_result write_disk(void *context, uint64_t lba, const unsigned char *sector)
{ return write_disk_batch(context, lba, sector, 1); }
static enum block_result flush_disk(void *context)
{
    (void)context;
    enum block_result r = usb_bot_flush(&disk.bot);
    if (r != BLOCK_OK && disk.online) { stop_storage(); }
    return r;
}
static void endpoint_context(unsigned char *p, unsigned type, unsigned packet, unsigned burst, uint64_t ring)
{
    put32(p + 4, (3u << 1) | (type << 3) | (burst << 8) | (packet << 16));
    put32(p + 8, (uint32_t)ring | 1);
    put32(p + 12, (uint32_t)(ring >> 32));
    put32(p + 16, 512);
}
static enum xhci_test_result
start_storage(struct session *source, struct usb_device_info *info, struct block_device *device)
{
    if (!info->mass_storage || info->speed == 2) { return XHCI_TEST_UNSUPPORTED; }
    unsigned in_packet = info->bulk_in_packet, out_packet = info->bulk_out_packet;
    if ((info->speed == 3 && (in_packet != 512 || out_packet != 512)) ||
        (info->speed == 4 && (in_packet != 1024 || out_packet != 1024)) ||
        (info->speed == 1 &&
         ((in_packet != 8 && in_packet != 16 && in_packet != 32 && in_packet != 64) ||
          (out_packet != 8 && out_packet != 16 && out_packet != 32 && out_packet != 64)))) {
        return XHCI_TEST_UNSUPPORTED;
    }
    disk.io = *source->io;
    disk.snapshot = *source->snapshot;
    disk.events = *source->event;
    disk.info = *info;
    disk.t = *source;
    struct session *t = &disk.t;
    t->io = &disk.io;
    t->snapshot = &disk.snapshot;
    t->event = &disk.events;
    disk.in = (struct pipe){.ring = t->m->bulk_in, .endpoint = (info->bulk_in & 15) * 2 + 1, .cycle = 1};
    disk.out = (struct pipe){.ring = t->m->bulk_out, .endpoint = (info->bulk_out & 15) * 2, .cycle = 1};
    if (!map(t, t->m->bulk_in, sizeof(t->m->bulk_in), &disk.in.dma) ||
        !map(t, t->m->bulk_out, sizeof(t->m->bulk_out), &disk.out.dma) ||
        !map(t, t->m->cbw, sizeof(t->m->cbw), &disk.cbw) || !map(t, t->m->csw, sizeof(t->m->csw), &disk.csw)) {
        return XHCI_TEST_DMA;
    }
    unsigned cs = t->snapshot->context64 ? 64 : 32;
    clear_input(t);
    put32(t->m->input + 4, 1u | (1u << disk.in.endpoint) | (1u << disk.out.endpoint));
    for (unsigned i = 0; i < cs; ++i) { t->m->input[cs + i] = t->m->output[i]; }
    unsigned highest = disk.in.endpoint > disk.out.endpoint ? disk.in.endpoint : disk.out.endpoint;
    uint32_t slot = (uint32_t)t->m->input[cs] | (uint32_t)t->m->input[cs + 1] << 8 |
        (uint32_t)t->m->input[cs + 2] << 16 | (uint32_t)t->m->input[cs + 3] << 24;
    put32(t->m->input + cs, (slot & ~(31u << 27)) | (highest << 27));
    endpoint_context(
        t->m->input + (disk.in.endpoint + 1) * cs, 6, info->bulk_in_packet, info->bulk_in_burst, disk.in.dma);
    endpoint_context(
        t->m->input + (disk.out.endpoint + 1) * cs, 2, info->bulk_out_packet, info->bulk_out_burst, disk.out.dma);
    disk.in.ring[255] = (struct xhci_trb){(uint32_t)disk.in.dma, (uint32_t)(disk.in.dma >> 32), 0, (6u << 10) | 3};
    disk.out.ring[255] = (struct xhci_trb){(uint32_t)disk.out.dma, (uint32_t)(disk.out.dma >> 32), 0, (6u << 10) | 3};
    t->s->phase = XHCI_STORAGE_CONFIG;
    enum xhci_test_result r = command(t, 12, t->input, (uint32_t)t->slot << 24, NULL);
    if (r != XHCI_TEST_OK) { return r; }
    r = request(t, 0, 9, info->configuration, 0);
    if (r != XHCI_TEST_OK) { return r; }
    info->configured = true;
    disk.info.configured = true;
    disk.online = true;
    struct usb_bot_io bot_io = {.transfer = bulk, .clear_halt = clear_halt};
    if (!usb_bot_attach(&disk.bot, &bot_io, device)) {
        disk.online = false;
        return XHCI_TEST_IO;
    }
    device->read = read_disk;
    device->write = write_disk;
    device->flush = flush_disk;
    device->context = NULL;
    device->read_batch = read_disk_batch;
    device->write_batch = write_disk_batch;
    return XHCI_TEST_OK;
}
bool xhci_storage_check(void)
{
    if (!disk.online || !disk.bot.ready) {
        console_write("USB check unavailable; run storageinit on a fresh boot.\n");
        return false;
    }
    struct session *t = &disk.t;
    unsigned char before[512], after[512];
    console_write("USB check: 300 descriptor/No-op pairs and sector-zero comparison; no disk writes.\n");
    if (read_disk(NULL, 0, before) != BLOCK_OK) { goto fail; }
    uint64_t started = t->io->ticks(t->io->observer.context);
    for (unsigned i = 0; i < 300; ++i) {
        if ((t->io->ticks(t->io->observer.context) - started) / t->io->hz >= 30) { goto fail; }
        if (command(t, 23, 0, 0, NULL) != XHCI_TEST_OK || control(t, 1, 18) != XHCI_TEST_OK) { goto fail; }
        struct usb_device_info observed = {.speed = disk.info.speed};
        if (!usb_parse_device(t->m->data, 18, &observed) || observed.vendor != disk.info.vendor ||
            observed.product != disk.info.product || observed.usb_version != disk.info.usb_version ||
            observed.max_packet != disk.info.max_packet) {
            goto fail;
        }
    }
    if (read_disk(NULL, 0, after) != BLOCK_OK) { goto fail; }
    for (unsigned i = 0; i < 512; ++i) {
        if (before[i] != after[i]) { goto fail; }
    }
    console_write("PASS: USB command/control ring reuse, device identity and sector zero unchanged; no disk writes.\n");
    return true;
fail:
    if (disk.online) {
        disk.bot.error = BLOCK_IO;
        stop_storage();
    }
    console_write("FAIL: USB ring check; capture storageinfo and reboot. No disk writes issued by this check.\n");
    return false;
}
void xhci_storage_info(void)
{
    console_write("USB BOT: ");
    console_write(disk.online && disk.bot.ready ? "ready; boot read-only, data opt-in" : "not ready");
    console_write(" result=");
    console_write(block_error(disk.bot.error));
    console_write("\n");
    if (disk.bot.vendor[0]) {
        console_write("SCSI vendor=");
        console_write(disk.bot.vendor);
        console_write(" product=");
        console_write(disk.bot.product);
        console_write("\n");
    }
    console_write("sense_key=");
    console_u64(disk.bot.sense_key);
    console_write(" ASC=");
    console_hex(disk.bot.asc);
    console_write(" ASCQ=");
    console_hex(disk.bot.ascq);
    console_write("\nring_wraps_in=");
    console_u64(disk.in.wraps);
    console_write(" out=");
    console_u64(disk.out.wraps);
    console_write(" events=");
    console_u64(disk.events / 256);
    console_write("\n");
    console_write("BOT last_opcode=");
    console_hex(disk.bot.trace.opcode);
    console_write(" stage=");
    console_u64(disk.bot.trace.stage);
    console_write(" lba=");
    console_u64(disk.bot.trace.lba);
    console_write(" expected=");
    console_u64(disk.bot.trace.expected);
    console_write(" actual=");
    console_u64(disk.bot.trace.actual);
    console_write(" CSW_status=");
    console_u64(disk.bot.trace.status);
    console_write(" residue=");
    console_u64(disk.bot.trace.residue);
    console_write(" sense_valid=");
    console_write(disk.bot.sense_valid ? "yes" : "no");
    console_write("\nCache policy=");
    console_write(
        disk.bot.write_through ? "device reports WCE=0 (write-through; rechecked at sync)"
                               : "SYNCHRONIZE CACHE required; no assumed write-through");
    console_write("\n");
    console_write("BOT stalls_recovered=");
    console_u64(disk.bot.stalls_recovered);
    console_write(" cache_query=");
    console_u64(disk.bot.cache_query);
    console_write("\n");
    console_write("Recovery rings: clears=");
    console_u64(disk.clears);
    console_write(" command_wraps=");
    console_u64(disk.t.command_wraps);
    console_write(" control_wraps=");
    console_u64(disk.t.ep_wraps);
    console_write("\n");
    if (disk.t.s) {
        console_write("xHCI event_type=");
        console_u64(disk.t.s->last_event_type);
        console_write(" completion=");
        console_u64(disk.t.s->last_completion);
        console_write(" halted=");
        console_write(disk.t.s->halted ? "yes" : "no");
        console_write("\n");
    }
}
static uint32_t transaction_translator(unsigned route, unsigned speed)
{
    if (!route || speed >= 3) { return 0; }
    if ((route >> 4) && nested.speed == 3) { return nested.control.slot | ((route >> 4) << 8); }
    return hub.speed == 3 ? hub.control.slot | ((route & 15) << 8) : 0;
}

static enum xhci_test_result enumerate_device(
    struct session *t, unsigned port, unsigned child, unsigned speed, unsigned protected_slot,
    struct usb_device_info *info, unsigned *length_out)
{
    const struct xhci_test_io *io = t->io;
    const struct xhci_snapshot *snapshot = t->snapshot;
    struct xhci_test_memory *m = t->m;
    struct xhci_test_state *s = t->s;
    s->phase = XHCI_PORT;
    info->port = (uint8_t)port;
    info->hub_route = (uint8_t)child;
    info->hub_port = (uint8_t)(child >> 4 ? child >> 4 : child);
    if (!child) {
        unsigned port_reg = t->op + 0x400 + (port - 1) * 16;
        uint32_t status;
        if (!rd(t, port_reg, &status)) { return XHCI_TEST_IO; }
        bool super = snapshot->port[port - 1].protocol_major == 3;
        uint32_t reset_bit = super ? 1u << 31 : 1u << 4;
        bool reset = super && (status & 3) == 3 && !(status & (15u << 5));
        if (!reset && !wr(t, port_reg, (status & ((1u << 9) | (7u << 25))) | reset_bit)) { return XHCI_TEST_IO; }
        uint64_t start = io->ticks(io->observer.context);
        for (unsigned spin = 0; !reset && spin < 20000000; ++spin) {
            if (!rd(t, port_reg, &status)) { return XHCI_TEST_IO; }
            if (!(status & 1)) { return XHCI_TEST_IO; }
            if (!(status & reset_bit) && (status & 2) && (!super || !(status & (15u << 5)))) {
                reset = true;
                break;
            }
            if (io->ticks(io->observer.context) - start >= io->hz * 2) { break; }
        }
        if (!reset) { return XHCI_TEST_TIMEOUT; }
        if (!wr(t, port_reg, (status & ((1u << 9) | (7u << 25))) | (status & 0xfe0000))) { return XHCI_TEST_IO; }
        speed = (status >> 10) & 15;
    }
    if (speed < 1 || speed > 4 || (child && speed == 4)) { return XHCI_TEST_UNSUPPORTED; }
    info->speed = (uint8_t)speed;
    unsigned packet = speed == 4 ? 512 : speed == 3 ? 64 : 8, cs = snapshot->context64 ? 64 : 32;
    s->phase = XHCI_SLOT;
    uint32_t result;
    enum xhci_test_result r = command(t, 9, 0, 0, &result);
    if (r != XHCI_TEST_OK) { return r; }
    unsigned slot = result >> 24;
    if (!slot || slot > 64 || slot > snapshot->slots || slot == protected_slot) { return XHCI_TEST_EVENT; }
    t->slot = info->slot = (uint8_t)slot;
    m->dcbaa[t->slot] = t->output;
    clear_input(t);
    put32(m->input + 4, 3);
    put32(m->input + cs, child | (speed << 20) | (1u << 27));
    put32(m->input + cs + 4, port << 16);
    put32(m->input + cs + 8, transaction_translator(child, speed));
    put32(m->input + 2 * cs + 4, (3u << 1) | (4u << 3) | (packet << 16));
    put32(m->input + 2 * cs + 8, (uint32_t)t->ep0 | 1);
    put32(m->input + 2 * cs + 12, (uint32_t)(t->ep0 >> 32));
    put32(m->input + 2 * cs + 16, 8);
    t->control_ring[t->control_trbs - 1] =
        (struct xhci_trb){(uint32_t)t->ep0, (uint32_t)(t->ep0 >> 32), 0, (6u << 10) | 3};
    s->phase = XHCI_ADDRESS;
    s->usb_requests = true; /* Address Device sends SET_ADDRESS on the USB wire. */
    r = command(t, 11, t->input, (uint32_t)t->slot << 24, NULL);
    if (r != XHCI_TEST_OK) { return r; }
    s->phase = XHCI_DESCRIPTOR;
    r = control(t, 1, 8);
    if (r != XHCI_TEST_OK) { return r; }
    unsigned encoded = m->data[7];
    unsigned mps = speed == 4 && encoded == 9 ? 512 : encoded;
    if (m->data[0] != 18 || m->data[1] != 1 ||
        (speed == 4 ? encoded != 9 : (mps != 8 && mps != 16 && mps != 32 && mps != 64)) || (speed == 3 && mps != 64) ||
        (speed == 2 && mps != 8)) {
        return XHCI_TEST_UNSUPPORTED;
    }
    if (mps != packet) {
        clear_input(t);
        put32(m->input + 4, 2);
        for (unsigned i = 0; i < cs; ++i) { m->input[2 * cs + i] = t->output_context[cs + i]; }
        put32(m->input + 2 * cs + 4, (3u << 1) | (4u << 3) | (mps << 16));
        r = command(t, 13, t->input, (uint32_t)t->slot << 24, NULL);
        if (r != XHCI_TEST_OK) { return r; }
    }
    info->max_packet = (uint16_t)mps;
    r = control(t, 1, 18);
    if (r != XHCI_TEST_OK) { return r; }
    if (m->data[7] != encoded || !usb_parse_device(m->data, 18, info)) { return XHCI_TEST_UNSUPPORTED; }
    s->phase = XHCI_CONFIG;
    r = control(t, 2, 9);
    if (r != XHCI_TEST_OK) { return r; }
    if (m->data[0] != 9 || m->data[1] != 2) { return XHCI_TEST_UNSUPPORTED; }
    unsigned length = m->data[2] | (unsigned)m->data[3] << 8;
    if (length < 9 || length > USB_CONFIGURATION_MAX) { return XHCI_TEST_UNSUPPORTED; }
    r = control(t, 2, length);
    if (r != XHCI_TEST_OK) { return r; }
    if (!usb_parse_configuration(m->data, length, info)) { return XHCI_TEST_UNSUPPORTED; }
    *length_out = length;
    return XHCI_TEST_OK;
}

static enum xhci_test_result enumerate_port(
    struct session *t, unsigned port, unsigned protected_slot, struct usb_device_info *info, unsigned *length)
{ return enumerate_device(t, port, 0, 0, protected_slot, info, length); }

static enum xhci_test_result
accessory_request(struct session *, const struct xhci_accessory *, unsigned, unsigned *, unsigned *);
static void report_accessory(const struct xhci_accessory *, unsigned, unsigned);
static bool release_slot(struct session *t)
{
    if (!t->slot) { return t->s->phase != XHCI_SLOT; }
    t->discarding_slot = true;
    if (command(t, 10, 0, (uint32_t)t->slot << 24, NULL) != XHCI_TEST_OK) { return false; }
    t->m->dcbaa[t->slot] = 0;
    return true;
}

static bool hub_delay(struct session *t, unsigned ms)
{
    uint64_t start = t->io->ticks(t->io->observer.context);
    for (unsigned spin = 0; spin < 300000000; ++spin) {
        if (t->io->ticks(t->io->observer.context) - start >= t->io->hz / 1000 * ms) { return true; }
    }
    return false;
}

static enum xhci_test_result hub_request(
    struct session *t, struct usb_hub *parent, unsigned type, unsigned number, unsigned value, unsigned port,
    unsigned bytes)
{
    parent->control.event = t->event;
    enum xhci_test_result result = request_index(&parent->control, type, number, value, port, bytes);
    return result;
}

static unsigned hub_status(struct session *t, struct usb_hub *parent, unsigned port)
{
    if (hub_request(t, parent, 0xa3, 0, 0, port, 4) != XHCI_TEST_OK) { return UINT32_MAX; }
    const unsigned char *p = t->m->data;
    return p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

static unsigned hub_reset(struct session *t, struct usb_hub *parent, unsigned port)
{
    enum {
        CONNECTED = 1,
        ENABLED = 2,
        OVERCURRENT = 8,
        RESET = 16,
        LOW = 1 << 9,
        HIGH = 1 << 10,
        RESET_CHANGED = 1 << 20
    };
    unsigned status = hub_status(t, parent, port);
    if (status == UINT32_MAX || !(status & CONNECTED) || (status & OVERCURRENT) ||
        hub_request(t, parent, 0x23, 3, 4, port, 0) != XHCI_TEST_OK) {
        return 0;
    }
    for (unsigned attempt = 0; attempt < 25; ++attempt) {
        if (!hub_delay(t, 10)) { return 0; }
        status = hub_status(t, parent, port);
        if (status == UINT32_MAX || !(status & CONNECTED) || (status & OVERCURRENT)) { return 0; }
        if ((status & (RESET_CHANGED | RESET | ENABLED)) == (RESET_CHANGED | ENABLED)) {
            if (hub_request(t, parent, 0x23, 1, 20, port, 0) != XHCI_TEST_OK ||
                ((status & (1u << 16)) && hub_request(t, parent, 0x23, 1, 16, port, 0) != XHCI_TEST_OK) ||
                !hub_delay(t, 10)) {
                return 0;
            }
            return status & HIGH ? 3 : status & LOW ? 2 : 1;
        }
    }
    return 0;
}

static enum xhci_test_result
hub_configure(struct session *t, struct usb_hub *parent, const struct usb_device_info *info, unsigned length)
{
    struct usb_boot_keyboard endpoint;
    if (info->speed == 2 || !usb_hub_endpoint(t->m->data, length, &endpoint)) { return XHCI_TEST_UNSUPPORTED; }
    enum xhci_test_result result = request(t, 0xa0, 6, 0x2900, 7);
    if (result != XHCI_TEST_OK) { return result; }
    unsigned bytes = t->m->data[0];
    if (bytes < 9 || bytes > 11) { return XHCI_TEST_UNSUPPORTED; }
    result = request(t, 0xa0, 6, 0x2900, bytes);
    if (result != XHCI_TEST_OK || !usb_parse_hub(t->m->data, bytes, &parent->descriptor)) {
        return result == XHCI_TEST_OK ? XHCI_TEST_UNSUPPORTED : result;
    }
    unsigned interval = endpoint.interval - 1, ep = (endpoint.endpoint & 15) * 2 + 1,
             cs = t->snapshot->context64 ? 64 : 32;
    if (info->speed == 1) {
        interval = 0;
        for (unsigned uf = endpoint.interval * 8; uf > 1; uf >>= 1) { ++interval; }
    }
    if (interval > 15 || endpoint.packet < (parent->descriptor.ports + 8u) / 8) { return XHCI_TEST_UNSUPPORTED; }
    uint64_t ring;
    struct xhci_trb *status_ring = parent == &hub ? t->m->hub_status : t->m->nested_status;
    if (!map(t, status_ring, sizeof(t->m->hub_status), &ring)) { return XHCI_TEST_DMA; }
    for (unsigned i = 0; i < XHCI_KEY_TRBS; ++i) { status_ring[i] = (struct xhci_trb){0}; }
    clear_input(t);
    put32(t->m->input + 4, 1u | (1u << ep));
    put32(t->m->input + cs, info->hub_route | (info->speed << 20) | (1u << 26) | (ep << 27));
    put32(t->m->input + cs + 4, ((unsigned)parent->descriptor.ports << 24) | ((unsigned)info->port << 16));
    uint32_t translator = transaction_translator(info->hub_route, info->speed);
    if (info->speed == 3) { translator = (unsigned)parent->descriptor.tt_think << 16; }
    put32(t->m->input + cs + 8, translator);
    unsigned char *context = t->m->input + (ep + 1) * cs;
    endpoint_context(context, 7, endpoint.packet, 0, ring);
    put32(context, interval << 16);
    put32(context + 16, endpoint.packet | ((unsigned)endpoint.packet << 16));
    result = command(t, 12, t->input, (uint32_t)t->slot << 24, NULL);
    if (result != XHCI_TEST_OK) { return result; }
    result = request(t, 0, 9, info->configuration, 0);
    if (result != XHCI_TEST_OK) { return result; }
    parent->control = *t;
    parent->root = info->port;
    parent->speed = info->speed;
    parent->route = info->hub_route;
    for (unsigned port = 1; port <= parent->descriptor.ports; ++port) {
        result = hub_request(t, parent, 0x23, 3, 8, port, 0);
        if (result != XHCI_TEST_OK) { return result; }
    }
    return hub_delay(t, 100 + parent->descriptor.power_ms_units * 2) ? XHCI_TEST_OK : XHCI_TEST_TIMEOUT;
}

static bool
enumeration_buffers(struct session *t, struct xhci_trb *ring, unsigned count, volatile unsigned char *output)
{
    t->slot = 0;
    t->ep = t->ep_wraps = 0;
    t->ep_cycle = 1;
    t->discarding_slot = false;
    t->control_ring = ring;
    t->control_trbs = count;
    t->output_context = output;
    for (unsigned i = 0; i < count; ++i) { ring[i] = (struct xhci_trb){0}; }
    for (unsigned i = 0; i < 2048; ++i) { output[i] = 0; }
    return map(t, ring, count * sizeof(*ring), &t->ep0) && map(t, (const void *)output, 2048, &t->output);
}

static enum xhci_test_result
hub_find_storage(struct session *t, struct usb_hub *parent, struct usb_device_info *info, unsigned *length)
{
    for (unsigned port = 1; port <= parent->descriptor.ports; ++port) {
        unsigned speed = hub_reset(t, parent, port);
        if (!speed || speed == 2) { continue; }
        unsigned route = parent->route ? parent->route | (port << 4) : port;
        if (!enumeration_buffers(t, t->m->ep0, XHCI_RING_TRBS, t->m->output)) { return XHCI_TEST_DMA; }
        *info = (struct usb_device_info){0};
        enum xhci_test_result result =
            enumerate_device(t, parent->root, route, speed, parent->control.slot, info, length);
        if (result == XHCI_TEST_OK && info->mass_storage) { return result; }
        if (result == XHCI_TEST_OK && info->device_class == 9 && parent == &hub) {
            if (!release_slot(t) || !enumeration_buffers(t, t->m->nested_control, XHCI_KEY_TRBS, t->m->nested_output)) {
                return XHCI_TEST_EVENT;
            }
            *info = (struct usb_device_info){0};
            result = enumerate_device(t, parent->root, route, speed, parent->control.slot, info, length);
            if (result == XHCI_TEST_OK) { result = hub_configure(t, &nested, info, *length); }
            if (result == XHCI_TEST_OK) {
                result = hub_find_storage(t, &nested, info, length);
                if (result != XHCI_TEST_NO_BOT) { return result; }
                t->slot = nested.control.slot;
            }
            nested = (struct usb_hub){0};
        }
        if (!release_slot(t)) { return XHCI_TEST_EVENT; }
        t->slot = 0;
    }
    return XHCI_TEST_NO_BOT;
}

static void report_route(unsigned route)
{
    if (route) {
        console_write(".");
        console_u64(route & 15);
    }
    if (route >> 4) {
        console_write(".");
        console_u64(route >> 4);
    }
}

enum xhci_test_result xhci_enumerate(
    const struct xhci_test_io *io, struct xhci_test_memory *m, struct xhci_test_state *s,
    const struct xhci_snapshot *snapshot, unsigned *event_cursor, struct usb_device_info *info,
    struct block_device *storage, const struct xhci_accessory *accessory)
{
    struct session t = {
        .io = io,
        .m = m,
        .s = s,
        .snapshot = snapshot,
        .op = snapshot->cap_length,
        .command = 4,
        .event = event_cursor,
        .command_cycle = 1,
        .ep_cycle = 1,
        .output_context = m->output,
        .control_ring = m->ep0,
        .control_trbs = XHCI_RING_TRBS};
    if (!rd(&t, 20, &t.db) || !rd(&t, 24, &t.rt)) { return XHCI_TEST_IO; }
    t.db &= ~3u;
    t.rt &= ~31u;
    unsigned limit = io->observer.span < 0xc000 ? io->observer.span : 0xc000;
    unsigned slots = snapshot->slots < 64 ? snapshot->slots : 64;
    if (t.db > limit - (slots + 1) * 4) { return XHCI_TEST_LAYOUT; }
    if (!map(&t, m->input, sizeof(m->input), &t.input) ||
        !map(&t, (const void *)m->output, sizeof(m->output), &t.output) || !map(&t, m->ep0, sizeof(m->ep0), &t.ep0) ||
        !map(&t, m->data, sizeof(m->data), &t.data)) {
        return XHCI_TEST_DMA;
    }
    if (accessory) {
        if (accessory->persistent) {
            if (disk.online) { return XHCI_TEST_USED; }
            disk.io = *io;
            disk.snapshot = *snapshot;
            disk.events = *event_cursor;
            disk.t = t;
            disk.t.io = &disk.io;
            disk.t.snapshot = &disk.snapshot;
            disk.t.event = &disk.events;
            disk.info = (struct usb_device_info){0};
            disk.online = true;
            disk.keyboard_only = true;
            xhci_keyboard_enable(true, 0);
            return XHCI_TEST_OK;
        }
        unsigned usage = 0, modifiers = 0;
        enum xhci_test_result result = accessory_request(&t, accessory, 0, &usage, &modifiers);
        if (!release_slot(&t) && result == XHCI_TEST_OK) { result = XHCI_TEST_EVENT; }
        if (result == XHCI_TEST_OK) { report_accessory(accessory, usage, modifiers); }
        return result;
    }
    s->phase = XHCI_PORT;
    if (storage) {
        hub = (struct usb_hub){0};
        nested = (struct usb_hub){0};
    }
    for (unsigned i = 0; i < snapshot->ports; ++i) {
        struct usb_port_snapshot port = snapshot->port[i];
        if (!rd(&t, t.op + 0x400 + i * 16, &port.status)) { return XHCI_TEST_IO; }
        if (!(storage ? xhci_storage_candidate(&port) : port.protocol_major == 2 && (port.status & 1))) { continue; }
        unsigned length;
        *info = (struct usb_device_info){0};
        enum xhci_test_result r = enumerate_port(&t, i + 1, 0, info, &length);
        if (r != XHCI_TEST_OK && r != XHCI_TEST_UNSUPPORTED) { return r; }
        if (storage && r == XHCI_TEST_OK && info->device_class == 9 && info->speed <= 3) {
            if (!release_slot(&t) || !enumeration_buffers(&t, m->hub_control, XHCI_KEY_TRBS, m->hub_output)) {
                return XHCI_TEST_EVENT;
            }
            /* Give the parent its own EP0 ring and output context. */
            *info = (struct usb_device_info){0};
            r = enumerate_port(&t, i + 1, 0, info, &length);
            if (r == XHCI_TEST_OK) { r = hub_configure(&t, &hub, info, length); }
            if (r == XHCI_TEST_OK) {
                r = hub_find_storage(&t, &hub, info, &length);
                if (r != XHCI_TEST_OK && r != XHCI_TEST_NO_BOT) { return r; }
                if (r == XHCI_TEST_NO_BOT) { t.slot = hub.control.slot; }
            }
            if (r != XHCI_TEST_OK) {
                hub = (struct usb_hub){0};
                if (!release_slot(&t)) { return XHCI_TEST_EVENT; }
            }
            if (!hub.root) {
                if (!enumeration_buffers(&t, m->ep0, XHCI_RING_TRBS, m->output)) { return XHCI_TEST_DMA; }
                continue;
            }
        }
        if (storage && (r != XHCI_TEST_OK || !info->mass_storage || info->speed == 2)) {
            if (!release_slot(&t)) { return XHCI_TEST_EVENT; }
            t.slot = 0;
            t.discarding_slot = false;
            t.ep = t.ep_wraps = 0;
            t.ep_cycle = 1;
            for (unsigned j = 0; j < t.control_trbs; ++j) { t.control_ring[j] = (struct xhci_trb){0}; }
            for (unsigned j = 0; j < 2048; ++j) { t.output_context[j] = 0; }
            continue;
        }
        if (r != XHCI_TEST_OK) { return r; }
        if (!storage && !info->mass_storage && !info->ecm.alternate && info->configurations > 1) {
            unsigned char original[USB_CONFIGURATION_MAX];
            for (unsigned j = 0; j < length; ++j) { original[j] = m->data[j]; }
            bool selected = false;
            for (unsigned config = 1; config < info->configurations && config < 8; ++config) {
                if (request(&t, 0x80, 6, 0x0200 | config, 9) != XHCI_TEST_OK) { break; }
                unsigned candidate_length = m->data[2] | (unsigned)m->data[3] << 8;
                if (candidate_length < 9 || candidate_length > USB_CONFIGURATION_MAX) { continue; }
                struct usb_device_info candidate = *info;
                if (request(&t, 0x80, 6, 0x0200 | config, candidate_length) != XHCI_TEST_OK) { break; }
                if (usb_parse_configuration(m->data, candidate_length, &candidate) && candidate.ecm.alternate) {
                    *info = candidate;
                    length = candidate_length;
                    selected = true;
                    break;
                }
            }
            if (!selected) {
                for (unsigned j = 0; j < length; ++j) { m->data[j] = original[j]; }
            }
        }
        /* BOT can reuse the descriptor DMA buffer during the attach. */
        inventory.length = 0;
        for (unsigned j = 0; j < length; ++j) { inventory.descriptor[j] = m->data[j]; }
        if (!storage && info->ecm.alternate && request(&t, 0x80, 6, 0x0300, 4) == XHCI_TEST_OK && m->data[0] >= 4 &&
            !(m->data[0] & 1) && m->data[1] == 3) {
            unsigned language = m->data[2] | (unsigned)m->data[3] << 8;
            unsigned value = 0x0300 | info->ecm.mac_index;
            if (language && request_index(&t, 0x80, 6, value, language, 26) == XHCI_TEST_OK) {
                info->ecm.mac_valid = usb_ecm_mac(m->data, 26, info->ecm.mac);
            }
        }
        if (storage) {
            r = start_storage(&t, info, storage);
            if (r != XHCI_TEST_OK) { return r; }
            if (info->hub_route) {
                struct usb_hub *parents[] = {&hub, &nested};
                for (unsigned parent = 0; parent < 2; ++parent) {
                    if (!parents[parent]->root) { continue; }
                    parents[parent]->control.io = disk.t.io;
                    parents[parent]->control.snapshot = disk.t.snapshot;
                    parents[parent]->control.event = disk.t.event;
                    parents[parent]->control.transfer_wait = disk.io.hz / 5;
                }
                console_write("USB hub ready root=");
                console_u64(info->port);
                console_write(" storage child=");
                console_u64(info->hub_route & 15);
                if (info->hub_route >> 4) {
                    console_write(".");
                    console_u64(info->hub_route >> 4);
                }
                console_write("\n");
            }
        }
        inventory.device = *info;
        inventory.controller = (uintptr_t)io->observer.context;
        inventory.length = length;
        return XHCI_TEST_OK;
    }
    return storage ? XHCI_TEST_NO_BOT : XHCI_TEST_UNSUPPORTED;
}

static enum xhci_test_result hid_configure(
    struct session *t, const struct usb_device_info *info, const struct usb_boot_keyboard *key,
    struct hid_endpoint *hid, bool is_mouse, bool report_only)
{
    unsigned ep = (key->endpoint & 15) * 2 + 1, cs = t->snapshot->context64 ? 64 : 32;
    unsigned interval = key->interval - 1;
    if (info->speed != 3 && info->speed != 4) {
        interval = 0;
        for (unsigned uf = (unsigned)key->interval * 8; uf > 1; uf >>= 1) { ++interval; }
        if (info->speed == 2 && key->packet > 8) { return XHCI_TEST_UNSUPPORTED; }
    } else if (interval > 15) {
        return XHCI_TEST_UNSUPPORTED;
    }
    hid->ring = is_mouse ? t->m->mouse_interrupt : t->m->key_interrupt;
    hid->report = is_mouse ? t->m->mouse_report : t->m->key_report;
    bool keyboard_reports = hid == &keyboard && (report_only || key->packet > 8);
    hid->transfer_bytes = is_mouse || keyboard_reports ? key->packet : 8;
    if (!map(t, hid->ring, sizeof(t->m->key_interrupt), &hid->ring_dma) ||
        !map(t, hid->report, sizeof(t->m->key_report), &hid->report_dma)) {
        return XHCI_TEST_DMA;
    }
    clear_input(t);
    put32(t->m->input + 4, 1u | (1u << ep));
    unsigned char *slot = t->m->input + cs;
    for (unsigned i = 0; i < cs; ++i) { slot[i] = t->output_context[i]; }
    slot[3] = (slot[3] & 7) | (unsigned char)(ep << 3);
    unsigned char *context = t->m->input + (ep + 1) * cs;
    endpoint_context(context, 7, key->packet, 0, hid->ring_dma);
    put32(context, interval << 16);
    put32(context + 16, hid->transfer_bytes | ((unsigned)key->packet << 16));
    enum xhci_test_result r = command(t, 12, t->input, (uint32_t)t->slot << 24, NULL);
    if (r == XHCI_TEST_OK) { r = request(t, 0, 9, info->configuration, 0); }
    unsigned protocol = 0;
    if (r == XHCI_TEST_OK && (is_mouse || keyboard_reports) && key->packet >= 3 && key->report_bytes &&
        key->report_bytes <= 512) {
        r = request_index(t, 0x81, 6, 0x2200, key->interface, key->report_bytes);
        if (r == XHCI_TEST_OK) {
            if (is_mouse && usb_parse_mouse_report(t->m->data, key->report_bytes, &hid->mouse_layout) &&
                (hid->mouse_layout.bits + 7u) / 8u + (hid->mouse_layout.report_id != 0) <= key->packet) {
                protocol = 1;
            }
            if (keyboard_reports && usb_parse_keyboard_report(t->m->data, key->report_bytes, &hid->keyboard_layout) &&
                (hid->keyboard_layout.bits + 7u) / 8u + (hid->keyboard_layout.report_id != 0) <= key->packet) {
                protocol = 1;
            }
        }
    }
    if (r == XHCI_TEST_OK && report_only && !protocol) { return XHCI_TEST_UNSUPPORTED; }
    if (r == XHCI_TEST_OK && !report_only) { r = request_index(t, 0x21, 11, protocol, key->interface, 0); }
    hid->report_protocol = protocol == 1;
    if (!is_mouse && !protocol) { hid->transfer_bytes = 8; }
    return r;
}

static enum xhci_test_result keyboard_input(
    struct session *t, const struct usb_device_info *info, const struct usb_boot_keyboard *key, unsigned *usage,
    unsigned *modifiers)
{
    struct hid_endpoint hid = {0};
    enum xhci_test_result r = hid_configure(t, info, key, &hid, false, false);
    uint64_t ring_dma = hid.ring_dma, buffer_dma = hid.report_dma;
    if (r != XHCI_TEST_OK) { return r; }
    unsigned ep = (key->endpoint & 15) * 2 + 1;
    struct xhci_trb *ring = t->m->key_interrupt;
    unsigned char *buffer = t->m->key_report;
    console_write("USB keyboard ready. Press a key within 8 seconds.\n");
    uint64_t start = t->io->ticks(t->io->observer.context), budget = t->io->hz * 8;
    /* One completed report at a time. The temporary ring is discarded with its slot. */
    for (unsigned at = 0; at < XHCI_KEY_TRBS - 1; ++at) {
        uint64_t elapsed = t->io->ticks(t->io->observer.context) - start;
        if (elapsed >= budget) { break; }
        publish(
            t, &ring[at],
            (struct xhci_trb){
                (uint32_t)buffer_dma, (uint32_t)(buffer_dma >> 32), 8, (1u << 10) | (1u << 5) | (1u << 2) | 1});
        sync(t);
        if (!wr(t, t->db + t->slot * 4, ep)) { return XHCI_TEST_IO; }
        uint32_t status;
        t->transfer_wait = budget - elapsed;
        r = event_for(t, 32, ring_dma + at * 16, ep, true, NULL, &status);
        t->transfer_wait = 0;
        if (r != XHCI_TEST_OK) { return r; }
        if ((status & 0xffffff) || buffer[1]) { continue; }
        unsigned code = 0;
        for (unsigned i = 2; i < 8; ++i) {
            unsigned keycode = buffer[i];
            if (keycode && keycode < 4) {
                code = 0;
                break;
            }
            if (keycode && !code) { code = keycode; }
        }
        if (code) {
            *usage = code;
            *modifiers = buffer[0];
            return XHCI_TEST_OK;
        }
    }
    return XHCI_TEST_TIMEOUT;
}

static enum xhci_test_result accessory_request(
    struct session *t, const struct xhci_accessory *accessory, unsigned protected, unsigned *usage, unsigned *modifiers)
{
    struct usb_device_info info = {0};
    unsigned length;
    enum xhci_test_result result = enumerate_port(t, accessory->port, protected, &info, &length);
    if (result != XHCI_TEST_OK) { return result; }
    if (accessory->keyboard) {
        struct usb_boot_keyboard key;
        return usb_find_boot_keyboard(t->m->data, length, &key) ? keyboard_input(t, &info, &key, usage, modifiers)
                                                                : XHCI_TEST_UNSUPPORTED;
    }
    console_write("USB accessory port=");
    console_u64(info.port);
    console_write(" VID=");
    console_hex(info.vendor);
    console_write(" PID=");
    console_hex(info.product);
    console_write("\n");
    report_configuration(t->m->data, length, &info);
    return XHCI_TEST_OK;
}

static void report_accessory(const struct xhci_accessory *accessory, unsigned usage, unsigned modifiers)
{
    if (!accessory->keyboard) {
        console_write("PASS: USB accessory descriptors read.\n");
        return;
    }
    console_write("PASS: USB keyboard usage=");
    console_hex(usage);
    console_write(" modifiers=");
    console_hex(modifiers);
    console_write("; keyboard slot released.\n");
}

static bool accessory_session(struct session *out, unsigned port, unsigned child, bool is_mouse)
{
    if (!disk.online || (!disk.bot.ready && !disk.keyboard_only) || disk.hid_blocked || disk.io.hz > UINT64_MAX / 8 ||
        (is_mouse ? mouse.slot : keyboard.slot)) {
        return false;
    }
    struct session t = disk.t;
    uint32_t status;
    if (!port || port > t.snapshot->ports ||
        (!child && (port == disk.info.port || port == mouse.port || port == keyboard.port)) ||
        t.snapshot->port[port - 1].protocol_major != 2 || !rd(&t, t.op + 0x400 + (port - 1) * 16, &status) ||
        !(status & 1)) {
        return false;
    }
    t.slot = 0;
    t.ep = t.ep_wraps = 0;
    t.ep_cycle = 1;
    t.control_ring = is_mouse ? t.m->mouse_control : t.m->key_control;
    t.control_trbs = XHCI_KEY_TRBS;
    /* An output context occupies 32 entries of at most 64 bytes. */
    t.output_context = is_mouse ? t.m->mouse_output : t.m->output + 2048;
    if (!map(&t, (const void *)t.output_context, 2048, &t.output) ||
        !map(&t, t.control_ring, sizeof(t.m->key_control), &t.ep0)) {
        return false;
    }
    for (unsigned i = 0; i < 2048; ++i) { t.output_context[i] = 0; }
    for (unsigned i = 0; i < XHCI_KEY_TRBS; ++i) {
        t.control_ring[i] = (struct xhci_trb){0};
        (is_mouse ? t.m->mouse_interrupt : t.m->key_interrupt)[i] = (struct xhci_trb){0};
    }
    *out = t;
    return true;
}

static void accessory_finish(const struct session *t, enum xhci_test_phase phase)
{
    disk.t.command = t->command;
    disk.t.command_cycle = t->command_cycle;
    disk.t.command_wraps = t->command_wraps;
    t->s->phase = phase;
}

void xhci_accessory_active(const struct xhci_accessory *accessory)
{
    if (!disk.online || !disk.bot.ready || disk.hid_blocked || disk.io.hz > UINT64_MAX / 8 || keyboard.slot) {
        console_write("USB keyboard test unavailable in this storage session.\n");
        return;
    }
    struct session t;
    if (!accessory_session(&t, accessory->port, 0, false)) {
        console_write(
            "USB keyboard test requires a connected spare USB2 port and a free accessory slot. See usbports.\n");
        return;
    }
    enum xhci_test_phase storage_phase = t.s->phase;
    unsigned usage = 0, modifiers = 0;
    enum xhci_test_result result = accessory_request(&t, accessory, disk.t.slot, &usage, &modifiers);
    enum xhci_test_phase failed_phase = t.s->phase;
    if (!release_slot(&t)) { disk.hid_blocked = true; }
    accessory_finish(&t, storage_phase);
    if (disk.hid_blocked) {
        console_write("USB keyboard slot cleanup unverified. Reboot before another test.\n");
        return;
    }
    if (result != XHCI_TEST_OK) {
        console_write("USB keyboard test ended: ");
        console_write(xhci_test_error(result));
        console_write(" phase=");
        console_u64(failed_phase);
        console_write("\n");
        return;
    }
    report_accessory(accessory, usage, modifiers);
}

static bool hid_attach(struct hid_endpoint *hid, unsigned port, unsigned child, unsigned speed)
{
    bool is_mouse = hid == &mouse;
    struct session t;
    if (!accessory_session(&t, port, child, is_mouse)) { return false; }
    enum xhci_test_phase phase = t.s->phase;
    struct usb_device_info info = {0};
    struct usb_boot_keyboard key;
    unsigned length;
    enum xhci_test_result result = enumerate_device(&t, port, child, speed, disk.t.slot, &info, &length);
    if (result == XHCI_TEST_OK) {
        bool found =
            is_mouse ? usb_find_boot_mouse(t.m->data, length, &key) : usb_find_boot_keyboard(t.m->data, length, &key);
        bool report_only = !found && usb_find_report_hid(t.m->data, length, &key);
        result =
            (found || report_only) ? hid_configure(&t, &info, &key, hid, is_mouse, report_only) : XHCI_TEST_UNSUPPORTED;
    }
    if (result == XHCI_TEST_OK) {
        hid->slot = t.slot;
        hid->port = port;
        hid->hub_port = child;
        hid->endpoint = (key.endpoint & 15) * 2 + 1;
        hid->identity = info;
        hid->index = hid->wraps = 0;
        hid->cycle = 1;
    } else if (!release_slot(&t)) {
        disk.hid_blocked = true;
    }
    accessory_finish(&t, phase);
    return result == XHCI_TEST_OK;
}

static void hid_detach(struct hid_endpoint *hid)
{
    if (hid->slot && disk.online) {
        struct session t = disk.t;
        t.slot = (uint8_t)hid->slot;
        enum xhci_test_phase phase = t.s->phase;
        hid->closing = true;
        if (!release_slot(&t)) { disk.hid_blocked = true; }
        accessory_finish(&t, phase);
    }
    hid->slot = hid->port = hid->hub_port = 0;
    hid->expected = 0;
    hid->identity = (struct usb_device_info){0};
    hid->report_protocol = false;
    hid->failed = hid->closing = false;
    if (hid == &keyboard) {
        keys.read = keys.queued = 0;
        keys.caps = false;
        for (unsigned i = 0; i < 32; ++i) { keys.previous[i] = 0; }
    } else {
        /* Release a desktop drag even when the mouse vanishes with a button down. */
        pointer.read = 0;
        pointer.queued = 1;
        pointer.events[0] = (struct usb_pointer_event){0};
    }
}

static void hid_enable(struct hid_endpoint *hid, bool enabled, unsigned port)
{
    if (hid->enabled == enabled && hid->selected == port) { return; }
    hid_detach(hid);
    hid->enabled = enabled;
    hid->selected = port;
    hid->seen = hid->seen_hub[0] = hid->seen_hub[1] = 0;
    hid->next_scan = 0;
}

void xhci_keyboard_enable(bool enabled, unsigned port) { hid_enable(&keyboard, enabled, port); }
void xhci_pointer_enable(bool enabled, unsigned port) { hid_enable(&mouse, enabled, port); }
void xhci_desktop_input(void)
{
    if (!keyboard.enabled) { xhci_keyboard_enable(true, 0); }
    if (!mouse.enabled) { xhci_pointer_enable(true, 0); }
}

static void hid_info(const struct hid_endpoint *hid, const char *label)
{
    console_write(label);
    if (disk.hid_blocked) {
        console_write("cleanup unverified; reboot required\n");
    } else if (!hid->enabled) {
        console_write("off\n");
    } else if (!hid->slot) {
        console_write(
            hub.root ? "waiting on USB2 root or hub port\n" : "waiting on storage controller USB2 root port\n");
    } else {
        console_write("active port=");
        console_u64(hid->port);
        report_route(hid->hub_port);
        console_write(" VID=");
        console_hex(hid->identity.vendor);
        console_write(" PID=");
        console_hex(hid->identity.product);
        if (hid == &mouse) {
            console_write(hid->report_protocol ? " wheel=report" : " wheel=boot");
            console_write(" wheel_events=");
            console_u64(pointer.wheel_events);
        }
        console_write("\n");
    }
}

void xhci_keyboard_info(void) { hid_info(&keyboard, "USB keyboard console="); }
void xhci_pointer_info(void) { hid_info(&mouse, "USB mouse="); }

static void hid_scan(struct session *t, struct hid_endpoint *hid, unsigned other_port, uint64_t now)
{
    if (!hid->enabled || (hid->next_scan && (int64_t)(now - hid->next_scan) < 0)) { return; }
    hid->next_scan = now + t->io->hz / 4;
    for (unsigned i = 0; i < t->snapshot->ports; ++i) {
        unsigned port = i + 1;
        if (port == disk.info.port || port == other_port || t->snapshot->port[i].protocol_major != 2 ||
            (hid->selected && port != hid->selected)) {
            continue;
        }
        unsigned mask = 1u << i;
        uint32_t status = 0;
        if (!rd(t, t->op + 0x400 + i * 16, &status) || !(status & 1) || (status & (1u << 17))) {
            hid->seen &= ~mask;
            if (port == hid->port) { hid_detach(hid); }
            if ((status & 1) && (status & (1u << 17))) {
                (void)wr(t, t->op + 0x400 + i * 16, (status & ((1u << 9) | (7u << 25))) | (1u << 17));
            }
        } else if (!hid->slot && !(hid->seen & mask) && !disk.hid_blocked) {
            hid->seen |= mask;
            if (hid_attach(hid, port, 0, 0)) { break; }
        }
    }
    if (!hub.root || (hid->selected && hid->selected != hub.root)) { return; }
    const struct hid_endpoint *other = hid == &keyboard ? &mouse : &keyboard;
    struct usb_hub *parents[] = {&hub, &nested};
    for (unsigned level = 0; level < 2; ++level) {
        struct usb_hub *parent = parents[level];
        if (!parent->root) { break; }
        for (unsigned child = 1; child <= parent->descriptor.ports; ++child) {
            unsigned route = parent->route ? parent->route | (child << 4) : child;
            if (route == disk.info.hub_route || route == nested.route ||
                (other->hub_port == route && other->port == hub.root)) {
                continue;
            }
            unsigned mask = 1u << child, status = hub_status(t, parent, child);
            if (status == UINT32_MAX) { return; }
            if (!(status & 1) || (status & (1u << 16))) {
                hid->seen_hub[level] &= ~mask;
                if (route == hid->hub_port && hid->port == hub.root) { hid_detach(hid); }
                if ((status & (1u << 16)) && hub_request(t, parent, 0x23, 1, 16, child, 0) != XHCI_TEST_OK) { return; }
            }
            if ((status & 1) && !hid->slot && !(hid->seen_hub[level] & mask) && !disk.hid_blocked) {
                hid->seen_hub[level] |= mask;
                unsigned speed = hub_reset(t, parent, child);
                if (speed && hid_attach(hid, hub.root, route, speed)) { return; }
            }
        }
    }
}

static void hid_submit(struct session *t, struct hid_endpoint *hid, bool room)
{
    if (hid->failed) {
        hid_detach(hid);
        hid->seen = hid->seen_hub[0] = hid->seen_hub[1] = 0;
        hid->next_scan = 0;
    }
    if (!hid->slot || hid->expected || !room || disk.hid_blocked) { return; }
    reserve_ring(t, hid->ring, hid->ring_dma, &hid->index, &hid->cycle, &hid->wraps, 1, XHCI_KEY_TRBS);
    unsigned at = hid->index++;
    hid->expected = hid->ring_dma + at * 16;
    publish(
        t, &hid->ring[at],
        (struct xhci_trb){
            (uint32_t)hid->report_dma, (uint32_t)(hid->report_dma >> 32), hid->transfer_bytes,
            (1u << 10) | (1u << 5) | (1u << 2) | hid->cycle});
    sync(t);
    if (!wr(t, t->db + hid->slot * 4, hid->endpoint)) { hid_detach(hid); }
}

int xhci_keyboard_getc(void)
{
    if ((!keyboard.enabled && !mouse.enabled) || !disk.online || (!disk.bot.ready && !disk.keyboard_only) ||
        disk.hid_blocked) {
        if (!disk.online || (!disk.bot.ready && !disk.keyboard_only)) {
            if (keyboard.slot) { hid_detach(&keyboard); }
            if (mouse.slot) { hid_detach(&mouse); }
        }
        return CONSOLE_NO_INPUT;
    }
    struct session *t = &disk.t;
    uint64_t now = t->io->ticks(t->io->observer.context);
    if (hub.root) {
        uint32_t status;
        if (!rd(t, t->op + 0x400 + (hub.root - 1) * 16, &status) || !(status & 1)) {
            disk.bot.error = BLOCK_NOT_READY;
            stop_storage();
            hid_detach(&keyboard);
            hid_detach(&mouse);
            return CONSOLE_RX_ERROR;
        }
    }
    hid_scan(t, &keyboard, mouse.port, now);
    hid_scan(t, &mouse, keyboard.port, now);
    if ((!keyboard.slot && !mouse.slot) || disk.hid_blocked) { return CONSOLE_NO_INPUT; }
    for (unsigned i = 0; i < 8; ++i) {
        struct completion event;
        int ready = take_event(t, &event);
        if (!ready) { break; }
        if (ready < 0 || (!hid_event(t, &event) && event.kind != 34)) {
            stop_storage();
            hid_detach(&keyboard);
            hid_detach(&mouse);
            return CONSOLE_RX_ERROR;
        }
    }
    unsigned max_keys = keyboard.report_protocol ? KEY_BITMAP_KEYS : 6;
    hid_submit(t, &keyboard, keys.queued <= KEY_QUEUE - max_keys);
    hid_submit(t, &mouse, pointer.queued < MOUSE_QUEUE);
    if (!keys.queued) { return CONSOLE_NO_INPUT; }
    int c = keys.input[keys.read];
    --keys.queued;
    keys.read = (keys.read + 1) % KEY_QUEUE;
    return c;
}

bool xhci_pointer_get(struct usb_pointer_event *event)
{
    if (!pointer.queued) { return false; }
    *event = pointer.events[pointer.read];
    pointer.read = (pointer.read + 1) % MOUSE_QUEUE;
    --pointer.queued;
    return true;
}
