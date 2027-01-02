#include "runtime_internal.h"
#include "xhci_test.h"
#include "console.h"

static struct xhci_test_memory usb_memory;
static struct xhci_test_state usb_state;
static bool usb_ready;
static uint32_t usb_bdf;
static uint16_t saved_command;
static _Alignas(4096) uint64_t usb_pd[512], usb_pt[512];

static void pci_select(uint32_t address)
{ __asm__ volatile("outl %0,%1" ::"a"(address), "Nd"((uint16_t)0xcf8) : "memory"); }
static uint32_t pci_read(uint32_t address)
{
    uint32_t value;
    pci_select(address);
    __asm__ volatile("inl %1,%0" : "=a"(value) : "Nd"((uint16_t)0xcfc));
    return value;
}
static void pci_write(uint32_t address, uint32_t value)
{
    pci_select(address);
    __asm__ volatile("outl %0,%1" ::"a"(value), "Nd"((uint16_t)0xcfc) : "memory");
}
static void pci_command(uint32_t bdf, uint16_t command)
{
    pci_select(bdf | 4);
    __asm__ volatile("outw %0,%1" ::"a"(command), "Nd"((uint16_t)0xcfc) : "memory");
}

static bool mmio_read(void *context, uint32_t offset, uint32_t *value)
{
    *value = *(volatile uint32_t *)((uintptr_t)context + offset);
    return true;
}
static bool mmio_write(void *context, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)((uintptr_t)context + offset) = value;
    return true;
}
static void dma_barrier(void *context)
{
    (void)context;
    __asm__ volatile("mfence" ::: "memory");
}
static uint64_t usb_ticks(void *context)
{
    (void)context;
    return x86_now_us();
}
static bool dma_identity(void *context, const void *address, size_t length, uint64_t *bus)
{
    (void)context;
    uintptr_t p = (uintptr_t)address, base = (uintptr_t)&usb_memory;
    if (p < base || p - base >= sizeof(usb_memory) || length > sizeof(usb_memory) - (p - base)) { return false; }
    *bus = p;
    return true;
}

#ifndef OUROS_X86_SHARED_CORE
/* Reuse the shared xHCI diagnostics with the x86 console backend. */
void console_write(const char *s) { x86_console_print(s); }
void console_hex(uint64_t value) { x86_print_hex64(value); }
void console_u64(uint64_t value)
{
    char text[21];
    unsigned at = sizeof(text) - 1;
    text[at] = 0;
    do {
        text[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    x86_console_print(text + at);
}

#endif

static uintptr_t map_bar(const struct x86_efi_handoff *boot, uint64_t base, uint64_t span)
{
    uint32_t width = 0x80000008, b, c, d;
    __asm__ volatile("cpuid" : "+a"(width), "=b"(b), "=c"(c), "=d"(d));
    width &= 255;
    if (width < 32 || width > 52 || base < 0x10000000 || !span || span > 0x200000 || base & 4095 || span & 4095 ||
        base + span < base || base + span > (UINT64_C(1) << width)) {
        return 0;
    }
    uint64_t end = base + span;
    for (uint64_t at = 0; at < boot->map_bytes; at += boot->descriptor_bytes) {
        struct efi_descriptor row;
        memcpy(&row, (const void *)(uintptr_t)(boot->map + at), sizeof(row));
        if (row.physical < end && base < row.physical + row.pages * 4096 && row.type != 0 && row.type != 11 &&
            row.type != 12) {
            return 0;
        }
    }
    for (unsigned i = 0; i < span / 4096; ++i) {
        usb_pt[i] = (base + (uint64_t)i * 4096) | UINT64_C(0x800000000000001b);
    }
    usb_pd[0] = (uintptr_t)usb_pt | 3;
    x86_pdpt[X86_USB_PDPT_SLOT] = (uintptr_t)usb_pd | 3;
    uint64_t root;
    __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=&r"(root)::"memory");
    return (uintptr_t)X86_USB_PDPT_SLOT << 30;
}

bool x86_usb_keyboard_init(const struct x86_efi_handoff *boot)
{
    for (unsigned function = 0; function < 256; ++function) {
        uint32_t bdf = UINT32_C(0x80000000) | (function << 8);
        if ((pci_read(bdf) & 0xffff) == 0xffff || (pci_read(bdf | 8) >> 8) != 0x0c0330) { continue; }
        uint32_t low = pci_read(bdf | 0x10), high = 0;
        if ((low & 1) || ((low & 6) != 0 && (low & 6) != 4)) { continue; }
        bool wide = (low & 6) == 4;
        if (wide) { high = pci_read(bdf | 0x14); }
        uint16_t command = (uint16_t)pci_read(bdf | 4);
        pci_command(bdf, command & ~6u);
        pci_write(bdf | 0x10, UINT32_MAX);
        if (wide) { pci_write(bdf | 0x14, UINT32_MAX); }
        uint64_t mask = pci_read(bdf | 0x10) & ~15u;
        mask |= wide ? (uint64_t)pci_read(bdf | 0x14) << 32 : UINT64_C(0xffffffff00000000);
        pci_write(bdf | 0x10, low);
        if (wide) { pci_write(bdf | 0x14, high); }
        uint64_t base = ((uint64_t)high << 32) | (low & ~15u), size = ~mask + 1;
        uintptr_t mapped = map_bar(boot, base, size);
        if (size < 4096 || !mapped) {
            x86_console_print("x86 USB BAR rejected base=");
            x86_print_hex64(base);
            x86_console_print(" size=");
            x86_print_hex64(size);
            x86_console_print("\n");
            pci_command(bdf, command);
            continue;
        }
        pci_command(bdf, command | 0x406);
        struct xhci_test_io io = {
            .observer = {mmio_read, (void *)mapped, (uint32_t)size},
            .write32 = mmio_write,
            .map_dma = dma_identity,
            .barrier = dma_barrier,
            .ticks = usb_ticks,
            .hz = 1000000};
        enum xhci_test_result result = xhci_keyboard_start(&io, &usb_memory, &usb_state);
        if (result == XHCI_TEST_OK) {
            usb_bdf = bdf;
            saved_command = command;
            usb_ready = true;
            x86_console_print("PASS: x86_64 xHCI keyboard controller initialized.\n");
            return true;
        }
        pci_command(bdf, usb_state.attempted ? command & ~4u : command);
        x86_console_print("x86_64 USB keyboard controller unavailable: ");
        x86_console_print(xhci_test_error(result));
        x86_console_print("\n");
        if (usb_state.attempted) { return false; }
    }
    return false;
}

int x86_usb_keyboard_getc(void)
{
    static bool observed;
    int key = usb_ready ? xhci_keyboard_getc() : -1;
    if (key >= 0 && !observed) {
        observed = true;
        x86_console_print("PASS: x86_64 USB HID keyboard report reached the console.\n");
    }
    return key;
}
void x86_usb_keyboard_shutdown(void)
{
    if (!usb_ready) { return; }
    (void)xhci_storage_quiesce();
    pci_command(usb_bdf, saved_command & ~4u);
    usb_ready = false;
}
