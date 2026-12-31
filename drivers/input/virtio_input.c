#include "fb_desktop.h"
/* Modern virtio-mmio input event queues, consumed by the terminal reader. */
#include "qemu_peripherals.h"
#include "console.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "input_axis.h"
#include <string.h>

enum { EVENTS = 16, DEVICES = 4 };
struct event {
    uint16_t type, code;
    int32_t value;
};
struct input_ring {
    struct {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    } desc[EVENTS];
    struct {
        uint16_t flags, index, id[EVENTS];
    } avail;
    volatile struct {
        uint16_t flags, index;
        struct {
            uint32_t id, length;
        } entry[EVENTS];
    } used;
    struct event events[EVENTS];
};
struct input {
    uintptr_t mmio;
    struct input_ring *ring;
    uint16_t consumed;
    int x, y, wheel;
    int32_t minimum[2], maximum[2];
    unsigned modifiers, owned, buttons;
    bool caps, absolute, changed, multitouch;
    struct input_touch touch;
};
static struct input devices[DEVICES];
static unsigned active, next;
static bool scanned;

static uint32_t read_reg(uintptr_t mmio, unsigned off) { return *(volatile uint32_t *)(mmio + off); }
static void write_reg(uintptr_t mmio, unsigned off, uint32_t value)
{
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint32_t *)(mmio + off) = value;
}
static void address(uintptr_t mmio, unsigned reg, const volatile void *p)
{
    uintptr_t physical = (uintptr_t)p;
    write_reg(mmio, reg, (uint32_t)physical);
    write_reg(mmio, reg + 4, (uint32_t)(physical >> 32));
}
static void offer(struct input *device, unsigned id)
{
    struct input_ring *q = device->ring;
    uint16_t at = q->avail.index;
    q->avail.id[at % EVENTS] = (uint16_t)id;
    device->owned |= 1u << id;
    __asm__ volatile("dmb sy" ::: "memory");
    q->avail.index = at + 1;
}
static bool absolute_range(uintptr_t mmio, unsigned code, int32_t *minimum, int32_t *maximum)
{
    volatile uint8_t *config = (volatile uint8_t *)(mmio + 0x100);
    config[0] = 0x12;
    config[1] = (uint8_t)code;
    __asm__ volatile("dmb sy" ::: "memory");
    if (config[2] < 20) { return false; }
    int32_t lo = (int32_t)read_reg(mmio, 0x108), hi = (int32_t)read_reg(mmio, 0x10c);
    if (hi <= lo) { return false; }
    *minimum = lo;
    *maximum = hi;
    return true;
}
static bool start(uintptr_t mmio, struct input *d)
{
    uint64_t backing;
    if (!page_pool_alloc(PAGE_POOL_DMA, 1, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &backing)) { return false; }
    const struct resource_range ranges[] = {
        {RESOURCE_MMIO, 0, mmio, 0x200}, {RESOURCE_DMA_MEMORY, 0, backing, PAGE_SIZE}};
    unsigned ticket = mmu_dma_buffer(backing, PAGE_SIZE) ? resource_acquire("virtio-input", ranges, 2) : 0;
    if (!ticket) {
        (void)page_free(backing);
        return false;
    }
    write_reg(mmio, 0x70, 0);
    if (read_reg(mmio, 0x70)) { goto fail; }
    write_reg(mmio, 0x70, 3);
    write_reg(mmio, 0x14, 1);
    if (!(read_reg(mmio, 0x10) & 1)) { goto fail; }
    write_reg(mmio, 0x24, 0);
    write_reg(mmio, 0x20, 0);
    write_reg(mmio, 0x24, 1);
    write_reg(mmio, 0x20, 1);
    write_reg(mmio, 0x70, 11);
    if (!(read_reg(mmio, 0x70) & 8)) { goto fail; }
    write_reg(mmio, 0x30, 0);
    if (read_reg(mmio, 0x34) < EVENTS || read_reg(mmio, 0x44)) { goto fail; }
    struct input_ring *q = (void *)(uintptr_t)backing;
    memset(q, 0, sizeof(*q));
    q->avail.flags = 1;
    *d = (struct input){.mmio = mmio, .ring = q};
    int32_t slot_min, slot_max;
    d->multitouch = absolute_range(mmio, 47, &slot_min, &slot_max) && slot_min == 0 && slot_max >= 1;
    for (unsigned axis = 0; axis < 2; ++axis) {
        d->minimum[axis] = 0;
        d->maximum[axis] = 32767;
        (void)absolute_range(mmio, d->multitouch ? 53 + axis : axis, &d->minimum[axis], &d->maximum[axis]);
    }
    for (unsigned i = 0; i < EVENTS; ++i) {
        q->desc[i].address = (uintptr_t)&q->events[i];
        q->desc[i].length = sizeof(struct event);
        q->desc[i].flags = 2;
        offer(d, i);
    }
    write_reg(mmio, 0x38, EVENTS);
    address(mmio, 0x80, q->desc);
    address(mmio, 0x90, &q->avail);
    address(mmio, 0xa0, &q->used);
    write_reg(mmio, 0x44, 1);
    write_reg(mmio, 0x70, 15);
    write_reg(mmio, 0x50, 0);
    return true;
fail:
    write_reg(mmio, 0x70, 0);
    if (!read_reg(mmio, 0x70)) {
        (void)resource_release(ticket);
        (void)page_free(backing);
    }
    return false;
}

bool qemu_input_start(void)
{
    if (!scanned && mmu_enabled()) {
        scanned = true;
        for (uintptr_t at = 0x0a000000; at < 0x0a004000 && active < DEVICES; at += 0x200) {
            if (read_reg(at, 0) == 0x74726976 && read_reg(at, 4) == 2 && read_reg(at, 8) == 18 &&
                start(at, &devices[active])) {
                ++active;
            }
        }
    }
    return active != 0;
}

static int key(struct input *d, struct event event)
{
    static const char plain[] = {
        [2] = '1',   '2',        '3', '4', '5', '6', '7', '8', '9', '0', '-', '=',       '\b',
        '\t',        [16] = 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[',       ']',
        '\n',        [30] = 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'',      '\x60',
        [43] = '\\', [44] = 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', [57] = ' '};
    static const char shifted[] = {[2] = '!',  '@', '#', '$',        '%',        '^',        '&',
                                   '*',        '(', ')', '_',        '+',        [26] = '{', '}',
                                   [39] = ':', '"', '~', [43] = '|', [51] = '<', '>',        '?'};
    unsigned code = event.code;
    if ((code >= 272 && code <= 274) || code == 330) {
        unsigned mask = code == 330 ? 1u : 1u << (code - 272);
        if (event.value) {
            d->buttons |= mask;
        } else {
            d->buttons &= ~mask;
        }
        d->changed = true;
        return CONSOLE_NO_INPUT;
    }
    unsigned flag = code == 42 ? 1
        : code == 54           ? 2
        : code == 29           ? 4
        : code == 97           ? 8
        : code == 56           ? 16
        : code == 100          ? 32
                               : 0;
    if (flag) {
        if (event.value) {
            d->modifiers |= flag;
        } else {
            d->modifiers &= ~flag;
        }
        return CONSOLE_NO_INPUT;
    }
    if (!event.value) { return CONSOLE_NO_INPUT; }
    if (code == 58 && event.value == 1) {
        d->caps = !d->caps;
        return CONSOLE_NO_INPUT;
    }
    if (code >= 59 && code <= 62 && (d->modifiers & 48)) { return CONSOLE_KEY_VT1 + (int)(code - 59); }
    if (code == 15 && (d->modifiers & 48) && fb_desktop_active()) {
        return event.value == 1 ? fb_desktop_cycle((d->modifiers & 3) != 0) : CONSOLE_NO_INPUT;
    }
    if (code == 15 && (d->modifiers & 3) && !(d->modifiers & 60) && fb_desktop_backtab()) { return CONSOLE_NO_INPUT; }
    if (fb_desktop_active() && (d->modifiers & 12) && (d->modifiers & 3)) {
        if (code == 46) { return DESKTOP_COPY; }
        if (code == 47) { return DESKTOP_PASTE; }
        if (code == 38) { return DESKTOP_LOCK; }
        if (code == 33) { return DESKTOP_FILES; }
        if (code == 20) { return DESKTOP_CONTROL; }
        if (code == 44) { return DESKTOP_SCALE; }
    }
    switch (code) {
        case 1: return 27;
        case 102: return CONSOLE_KEY_HOME;
        case 103: return CONSOLE_KEY_UP;
        case 104: return CONSOLE_KEY_PAGE_UP;
        case 105: return CONSOLE_KEY_LEFT;
        case 106: return CONSOLE_KEY_RIGHT;
        case 107: return CONSOLE_KEY_END;
        case 108: return CONSOLE_KEY_DOWN;
        case 109: return CONSOLE_KEY_PAGE_DOWN;
        case 111: return CONSOLE_KEY_DELETE;
        default: break;
    }
    int ch = code < sizeof(plain) ? plain[code] : 0;
    bool shift = (d->modifiers & 3) != 0;
    if (ch >= 'a' && ch <= 'z') {
        if (d->modifiers & 12) { return ch - 'a' + 1; }
        return d->caps != shift ? ch - 'a' + 'A' : ch;
    }
    if (shift && code < sizeof(shifted) && shifted[code]) { ch = shifted[code]; }
    return ch ? ch : CONSOLE_NO_INPUT;
}

static int handle(struct input *d, struct event e)
{
    if (d->multitouch) {
        struct input_touch *touch = &d->touch;
        if (!e.type && e.code == 3) { *touch = (struct input_touch){0}; } /* SYN_DROPPED */
        if (!e.type && !e.code) {
            uint64_t hz = timer_frequency(), now = timer_ticks();
            struct input_gesture gesture = input_touch_frame(touch, (now / hz) * 1000 + (now % hz) * 1000 / hz);
            if (gesture.pointer) { fb_desktop_gesture(&gesture); }
        } else if (e.type == 3) {
            if (e.code == 47) {
                touch->selected = (unsigned)e.value;
            } else if (touch->selected < INPUT_TOUCH_SLOTS) {
                struct input_touch_contact *contact = &touch->slots[touch->selected];
                if (e.code == 57) {
                    if (e.value >= 0 && (!contact->active || contact->tracking != e.value)) {
                        if (contact->active) { touch->tap_candidate = false; }
                        *contact = (struct input_touch_contact){.active = true, .tracking = e.value};
                    } else if (e.value < 0) {
                        contact->active = false;
                    }
                } else if (e.code == 53) {
                    contact->x = input_absolute(e.value, d->minimum[0], d->maximum[0]);
                    contact->has_x = true;
                } else if (e.code == 54) {
                    contact->y = input_absolute(e.value, d->minimum[1], d->maximum[1]);
                    contact->has_y = true;
                }
            }
        }
        return CONSOLE_NO_INPUT;
    }
    if (e.type == 1) { return key(d, e); }
    if ((e.type == 2 || e.type == 3) && e.code <= 1) {
        bool absolute = e.type == 3;
        if (absolute != d->absolute) { d->x = d->y = absolute ? 16384 : 0; }
        d->absolute = absolute;
        int *axis = e.code ? &d->y : &d->x;
        *axis =
            absolute ? input_absolute(e.value, d->minimum[e.code], d->maximum[e.code]) : input_relative(*axis, e.value);
        d->changed = true;
    } else if (e.type == 2 && e.code == 8 && e.value >= -127 && e.value <= 127) {
        d->wheel += e.value;
        if (d->wheel > 127) { d->wheel = 127; }
        if (d->wheel < -127) { d->wheel = -127; }
        d->changed = true;
    } else if (!e.type && !e.code && d->changed) {
        fb_desktop_pointer(d->x, d->y, d->absolute, d->buttons, d->wheel);
        d->wheel = 0;
        if (!d->absolute) { d->x = d->y = 0; }
        d->changed = false;
    }
    return CONSOLE_NO_INPUT;
}

int qemu_input_getc(void)
{
    for (unsigned pass = 0; pass < active; ++pass) {
        unsigned index = (next + pass) % active;
        struct input *d = &devices[index];
        struct input_ring *q = d->ring;
        if (!d->mmio) { continue; }
        for (unsigned step = 0; step < EVENTS; ++step) {
            uint16_t delta = (uint16_t)(q->used.index - d->consumed);
            if (!delta) { break; }
            __asm__ volatile("dmb sy" ::: "memory");
            unsigned slot = d->consumed++ % EVENTS, id = q->used.entry[slot].id, length = q->used.entry[slot].length;
            if (delta > EVENTS || id >= EVENTS || !(d->owned & (1u << id))) {
                write_reg(d->mmio, 0x70, 128);
                d->mmio = 0;
                break;
            }
            d->owned &= ~(1u << id);
            int ch = length == sizeof(struct event) ? handle(d, q->events[id]) : CONSOLE_NO_INPUT;
            offer(d, id);
            write_reg(d->mmio, 0x50, 0);
            if (ch != CONSOLE_NO_INPUT) {
                next = (index + 1) % active;
                return ch;
            }
        }
        if (d->mmio) { write_reg(d->mmio, 0x64, read_reg(d->mmio, 0x60)); }
    }
    return CONSOLE_NO_INPUT;
}
