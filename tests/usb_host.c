#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb.h"
#include "dt_property.h"
#include "console.h"
#include "xhci_test.h"
void ring_tests(void);
void platform_usb_test(uintptr_t dtb, uintptr_t uart_base)
{
    (void)dtb;
    (void)uart_base;
}
void platform_usb_irq_test(uintptr_t dtb, const char *affinity, enum xhci_irq_mode mode)
{
    (void)dtb;
    (void)affinity;
    (void)mode;
}
void platform_usb_storage_irq_check(uintptr_t dtb, const char *affinity)
{
    (void)dtb;
    (void)affinity;
}
void platform_usb_enumerate(uintptr_t dtb, uintptr_t uart_base)
{
    (void)dtb;
    (void)uart_base;
}
bool platform_usb_storage_attach(uintptr_t dtb, uintptr_t uart_base, struct block_device *device)
{
    (void)dtb;
    (void)uart_base;
    (void)device;
    return false;
}
static char output[16384];
static size_t output_length;
void console_write(const char *text)
{
    size_t n = strlen(text);
    assert(n < sizeof(output) - output_length);
    memcpy(output + output_length, text, n + 1);
    output_length += n;
}
void console_putc(char value)
{
    char s[2] = {value, 0};
    console_write(s);
}
void console_u64(uint64_t value)
{
    char s[32];
    snprintf(s, sizeof(s), "%llu", (unsigned long long)value);
    console_write(s);
}
void console_hex(uint64_t value)
{
    char s[32];
    snprintf(s, sizeof(s), "0x%016llx", (unsigned long long)value);
    console_write(s);
}
static void clear_output(void)
{
    output_length = 0;
    output[0] = 0;
}
static uint32_t registers[0xc000 / 4], reads, fail_at;
static bool read_mock(void *context, uint32_t offset, uint32_t *value)
{
    (void)context;
    assert(!(offset & 3) && offset < sizeof(registers));
    ++reads;
    if (offset == fail_at) { return false; }
    *value = registers[offset / 4];
    return true;
}
static void seed(void)
{
    memset(registers, 0, sizeof(registers));
    reads = 0;
    fail_at = UINT32_MAX;
    registers[0] = 0x01100040;
    registers[1] = (4u << 24) | (2u << 8) | 32;
    registers[4] = (0x100u << 16) | 5;
    registers[5] = 0x1000;
    registers[6] = 0x2000;
    registers[0x40 / 4] = 1;
    registers[0x48 / 4] = 1;
    registers[0x440 / 4] = 1 | 2 | 512 | (3u << 10); /* Connected HS port. */
    registers[0x450 / 4] = 512; /* Disconnected companion port. */
    registers[0x460 / 4] = 1 | 2 | 512 | (4u << 10);
    registers[0x470 / 4] = 512;
    registers[0x400 / 4] = 0x02000402;
    registers[0x404 / 4] = 0x20425355;
    registers[0x408 / 4] = 0x0201;
    registers[0x410 / 4] = 0x03000002;
    registers[0x414 / 4] = 0x20425355;
    registers[0x418 / 4] = 0x0203;
}
static void observer_tests(void)
{
    struct xhci_observer io = {read_mock, NULL, sizeof(registers)};
    struct xhci_snapshot out;
    seed();
    uint32_t saved[sizeof(registers) / 4];
    memcpy(saved, registers, sizeof(saved));
    assert(xhci_observe(&io, &out) == USB_PROBE_OK);
    assert(out.version == 0x110 && out.ports == 4 && out.slots == 32 && out.interrupters == 2);
    assert(out.address64 && out.context64 && out.command == 1 && !out.status && out.page_sizes == 1);
    assert(out.port[0].protocol_major == 2 && out.port[2].protocol_major == 3);
    assert((out.port[0].status >> 10 & 15) == 3 && !(out.port[1].status & 1));
    assert(!memcmp(saved, registers, sizeof(saved))); /* No writable I/O interface exists. */
    seed();
    fail_at = 0x440;
    assert(xhci_observe(&io, &out) == USB_PROBE_IO);
    seed();
    registers[0] = UINT32_MAX;
    assert(xhci_observe(&io, &out) == USB_PROBE_IO && reads == 1);
    seed();
    registers[0] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[0] = 0x01000021;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[1] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[1] = (33u << 24) | 0x101;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[1] = (32u << 24) | 0x101;
    assert(xhci_observe(&io, &out) == USB_PROBE_OK);
    seed();
    registers[5] = 0xc000;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[6] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[4] = (0x3000u << 16) | 1;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[0x408 / 4] = 0x0200;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[0x418 / 4] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_OK);
    seed();
    registers[0x418 / 4] = 0x0202;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[0x408 / 4] |= 1u << 28;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[0x404 / 4] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    seed();
    registers[4] = 0;
    assert(xhci_observe(&io, &out) == USB_PROBE_OK && !out.port[0].protocol_major);
    seed();
    registers[4] = (8u << 16) | 1;
    registers[0x20 / 4] = 0x02000402;
    registers[0x24 / 4] = 0x20425355;
    registers[0x28 / 4] = 0x0201;
    registers[0x30 / 4] = 0x03000002;
    registers[0x34 / 4] = 0x20425355;
    registers[0x38 / 4] = 0x0203;
    assert(
        xhci_observe(&io, &out) == USB_PROBE_OK && out.port[0].protocol_major == 2 && out.port[2].protocol_major == 3);
    seed();
    registers[0x44 / 4] = 1 | (1u << 11);
    assert(xhci_observe(&io, &out) == USB_PROBE_OK && (out.status & 1));
    seed();
    io.span = 0x450;
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    io.span = sizeof(registers);
    seed();
    registers[4] = 0x100u << 16;
    for (unsigned i = 0; i < 65; ++i) { registers[0x100 + i] = 0x104; }
    assert(xhci_observe(&io, &out) == USB_PROBE_LAYOUT);
    assert(xhci_observe(NULL, &out) == USB_PROBE_ARGUMENT);
    assert(xhci_observe(&io, NULL) == USB_PROBE_ARGUMENT);
    uint32_t random = 0x12345678;
    for (unsigned i = 0; i < 10000; ++i) {
        seed();
        random = random * 1664525u + 1013904223u;
        unsigned at = random % (sizeof(registers) / 4);
        registers[at] = random ^ (random >> 11);
        (void)xhci_observe(&io, &out);
    }
    puts(
        "PASS: xHCI capabilities, port/protocol snapshots, invalid layouts, I/O failures, bounded chains and 10000 mutations");
}
static void dt_tests(void)
{
    unsigned char boot_dtb[] = {
        0xd0, 0x0d, 0xfe, 0xed, 0,   0, 0, 134, 0, 0,   0,   56,  0,   0,   0,   124, 0,   0,   0,   40,  0,   0, 0,
        17,   0,    0,    0,    16,  0, 0, 0,   0, 0,   0,   0,   10,  0,   0,   0,   68,  0,   0,   0,   0,   0, 0,
        0,    0,    0,    0,    0,   0, 0, 0,   0, 0,   0,   0,   0,   1,   0,   0,   0,   0,   0,   0,   0,   1, 'c',
        'h',  'o',  's',  'e',  'n', 0, 0, 0,   0, 0,   1,   'b', 'o', 'o', 't', 'l', 'o', 'a', 'd', 'e', 'r', 0, 0,
        0,    0,    0,    3,    0,   0, 0, 4,   0, 0,   0,   0,   0,   0,   0,   4,   0,   0,   0,   2,   0,   0, 0,
        2,    0,    0,    0,    2,   0, 0, 0,   9, 'b', 'o', 'o', 't', '-', 'm', 'o', 'd', 'e', 0};
    assert(pi5_usb_boot_selected(boot_dtb, sizeof(boot_dtb)));
    unsigned char *mode = boot_dtb + 107;
    *mode = 1;
    assert(!pi5_usb_boot_selected(boot_dtb, sizeof(boot_dtb)));
    *mode = 5;
    assert(!pi5_usb_boot_selected(boot_dtb, sizeof(boot_dtb)));
    *mode = 4;
    assert(!pi5_usb_boot_selected(boot_dtb, sizeof(boot_dtb) - 1));
    puts("PASS: firmware USB boot source selection, SD and other mode refusal, and truncated DT rejection");
    FILE *f = fopen(".dist/rpi5-firmware/bcm2712-rpi-5-b.dtb", "rb");
    assert(f);
    assert(!fseek(f, 0, SEEK_END));
    long n = ftell(f);
    assert(n > 40);
    rewind(f);
    unsigned char *data = malloc((size_t)n);
    assert(data && fread(data, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    assert(!pi5_usb_boot_selected(data, (size_t)n)); /* Firmware adds the property at boot. */
    struct pi5_usb_description d;
    for (unsigned i = 0; i < 2; ++i) {
        assert(pi5_usb_describe(data, (size_t)n, i, &d));
        assert(d.bus_address == 0xc040200000ULL + (uint64_t)i * 0x100000 && d.span == 0x100000);
        assert(!strcmp(d.status, "okay") && strstr(d.path, "/rp1/usb@"));
    }
    assert(!pi5_usb_describe(data, (size_t)n, 2, &d));
    assert(!pi5_usb_describe(data, (size_t)n - 1, 0, &d));
    assert(!pi5_usb_describe(NULL, 0, 0, &d));
    assert(!pi5_usb_describe(data, (size_t)n, 0, NULL));
    assert(pi5_usb_describe(data, (size_t)n, 0, &d));
    /* Command routing must refuse Pi MMIO on QEMU and unconfirmed mappings. */
    usb_setup("qemu_virt", 1, 0x9000000);
    clear_output();
    assert(usb_command("usbprobe") && strstr(output, "no MMIO attempted"));
    clear_output();
    assert(usb_command("usbdevices") && strstr(output, "USB inventory empty"));
    clear_output();
    assert(usb_command("usbports") && strstr(output, "USB ports unavailable"));
    clear_output();
    assert(usb_command("usbkeytest 2") && strstr(output, "USB keyboard test unavailable"));
    clear_output();
    assert(usb_command("usbkeytest 33") && strstr(output, "Usage: usbkeytest"));
    clear_output();
    assert(usb_command("usbcheck") && strstr(output, "USB check unavailable"));
    assert(!usb_command("unrecognized"));
    usb_setup("rpi5", (uintptr_t)data, 0x107d001000ULL);
    clear_output();
    assert(usb_command("usbprobe") && strstr(output, "probe disabled"));
    usb_setup("rpi5-header", (uintptr_t)data, 0x1c00030000ULL);
    clear_output();
    assert(usb_command("usbinfo"));
    assert(strstr(output, "0x0000001c00200000") && strstr(output, "0x0000001c00300000"));
    assert(!strstr(output, "Reading controller registers now"));
    /* Native command build intentionally excludes the Pi MMIO implementation. */
    clear_output();
    assert(usb_command("usbprobe") && strstr(output, "Pi MMIO unavailable in this build"));
    const unsigned char *p;
    uint32_t length;
    assert(dt_property(data, (size_t)n, d.path, "reg", &p, &length) && length == 16);
    unsigned char *reg = data + (p - data);
    unsigned char saved = reg[7];
    reg[7] ^= 4;
    assert(!pi5_usb_describe(data, (size_t)n, 0, &d));
    reg[7] = saved;
    assert(dt_property(data, (size_t)n, "/aliases", "usb0", &p, &length));
    unsigned char *alias = data + (p - data);
    saved = alias[length - 1];
    alias[length - 1] = 'x';
    assert(!pi5_usb_describe(data, (size_t)n, 0, &d));
    alias[length - 1] = saved;
    saved = alias[3];
    alias[3] = 0;
    assert(!pi5_usb_describe(data, (size_t)n, 0, &d));
    alias[3] = saved;
    uint32_t random = 0x51bc762;
    for (unsigned i = 0; i < 2000; ++i) {
        random = random * 1664525u + 1013904223u;
        size_t at = random % (size_t)n;
        saved = data[at];
        data[at] ^= (unsigned char)(1u << (i % 8));
        (void)pi5_usb_describe(data, (size_t)n, i % 2, &d);
        data[at] = saved;
    }
    free(data);
    puts("PASS: both actual Pi DT USB hosts, alias/reg validation, truncation and 2000 DT mutations");
    puts(
        "PASS: command routing, QEMU refusal, UART mapping guard and DT-only USB inventory with correct CPU candidates");
}
static void descriptor_tests(void)
{
    const unsigned char device[] = {18, 1, 0, 2, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1};
    unsigned char config[256] = {9,    2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0,    0, 2, 8, 6,
                                 0x50, 0, 7,  5, 2, 2, 0, 2,    0,  7, 5, 0x81, 2, 0, 2, 0};
    struct usb_device_info info = {0};
    assert(usb_parse_device(device, sizeof(device), &info) && info.vendor == 0x1234 && info.product == 0x5678);
    assert(
        usb_parse_configuration(config, 32, &info) && info.mass_storage && info.bulk_in == 0x81 && info.bulk_out == 2);
    assert(info.bulk_in_packet == 512 && info.bulk_out_packet == 512 && info.configuration == 1);
    const unsigned char super_device[] = {18, 1, 0, 3, 0, 0, 0, 9, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1};
    unsigned char super_config[] = {9, 2, 44, 0, 1,  1,  0, 0x80, 50, 9, 4, 0,    0, 2, 8, 6, 0x50, 0,  7, 5, 2, 2,
                                    0, 4, 0,  6, 48, 15, 0, 0,    0,  7, 5, 0x81, 2, 0, 4, 0, 6,    48, 3, 0, 0, 0};
    struct usb_device_info super = {.speed = 4};
    assert(usb_parse_device(super_device, sizeof(super_device), &super) && super.max_packet == 512);
    assert(
        usb_parse_configuration(super_config, sizeof(super_config), &super) && super.mass_storage &&
        super.bulk_in_burst == 3 && super.bulk_out_burst == 15);
    super_config[27] = 16;
    assert(!usb_parse_configuration(super_config, sizeof(super_config), &super));
    const unsigned char uas[] = {9, 2, 46, 0, 1,    1, 0, 0x80, 50, 9, 4, 0, 0, 4, 8, 6, 0x62, 0, 7,    5, 1, 2, 0,
                                 2, 0, 7,  5, 0x82, 2, 0, 2,    0,  7, 5, 3, 2, 0, 2, 0, 7,    5, 0x84, 2, 0, 2, 0};
    assert(usb_parse_configuration(uas, sizeof(uas), &info) && info.uas_advertised && !info.mass_storage);
    unsigned char dual[32 + sizeof(uas) - 9];
    memcpy(dual, config, 32);
    memcpy(dual + 32, uas + 9, sizeof(uas) - 9);
    dual[2] = sizeof(dual);
    dual[35] = 1; /* UAS alternate setting alongside BOT setting zero. */
    assert(usb_parse_configuration(dual, sizeof(dual), &info) && info.uas_advertised && info.mass_storage);
    for (unsigned i = 0; i < 32; ++i) { assert(!usb_parse_configuration(config, i, &info)); }
    config[9] = 0;
    assert(!usb_parse_configuration(config, 32, &info));
    config[9] = 9;
    config[27] = 0x82;
    assert(usb_parse_configuration(config, 32, &info));
    config[20] = 0x82;
    assert(!usb_parse_configuration(config, 32, &info));
    config[20] = 2;
    config[27] = 0x81;
    config[4] = 2;
    assert(!usb_parse_configuration(config, 32, &info));
    config[4] = 1;
    const unsigned char extra[] = {9, 4, 1, 0, 0, 0xff, 0, 0, 0, 0, 0};
    memcpy(config + 32, extra, sizeof(extra));
    config[2] = 43;
    config[4] = 2;
    assert(!usb_parse_configuration(config, 43, &info));
    config[2] = 32;
    config[4] = 1;
    const unsigned char keyboard[] = {9, 2, 34,   0,    1, 1, 0, 0x80, 50, 9, 4, 0, 0,    1, 3, 1, 1,
                                      0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0, 7, 5, 0x81, 3, 8, 0, 10};
    assert(usb_parse_configuration(keyboard, sizeof(keyboard), &info) && !info.mass_storage);
    struct usb_boot_keyboard key = {0};
    assert(usb_find_boot_keyboard(keyboard, sizeof(keyboard), &key));
    assert(key.interface == 0 && key.endpoint == 0x81 && key.packet == 8 && key.interval == 10);
    assert(!usb_find_boot_keyboard(keyboard, sizeof(keyboard) - 1, &key) && key.endpoint == 0x81);
    assert(!usb_find_boot_keyboard(config, 32, &key));
    unsigned char composite[32 + sizeof(keyboard) - 9];
    memcpy(composite, config, 32);
    memcpy(composite + 32, keyboard + 9, sizeof(keyboard) - 9);
    composite[2] = sizeof(composite);
    composite[4] = 2;
    composite[34] = 1;
    composite[52] = 0x83;
    assert(usb_parse_configuration(composite, sizeof(composite), &info) && info.interfaces == 2 && info.mass_storage);
    assert(usb_find_boot_keyboard(composite, sizeof(composite), &key) && key.interface == 1 && key.endpoint == 0x83);
    composite[52] = 0x81;
    assert(!usb_parse_configuration(composite, sizeof(composite), &info));
    unsigned char mouse[sizeof(keyboard)];
    memcpy(mouse, keyboard, sizeof(mouse));
    mouse[16] = 2;
    mouse[31] = 4;
    assert(usb_find_boot_mouse(mouse, sizeof(mouse), &key) && key.endpoint == 0x81 && key.packet == 4);
    assert(!usb_find_boot_keyboard(mouse, sizeof(mouse), &key));
    mouse[15] = 0;
    mouse[16] = 0;
    assert(usb_find_report_hid(mouse, sizeof(mouse), &key) && key.endpoint == 0x81 && key.packet == 4);
    assert(!usb_find_boot_mouse(mouse, sizeof(mouse), &key));
    mouse[15] = 1;
    mouse[16] = 2;
    mouse[31] = 2;
    assert(!usb_find_boot_mouse(mouse, sizeof(mouse), &key));
    const unsigned char report[] = {5, 0x80, 0x7f, 0xfe};
    struct usb_pointer_event pointer;
    assert(!usb_decode_boot_mouse(report, 2, &pointer));
    assert(
        usb_decode_boot_mouse(report, 3, &pointer) && pointer.dx == -128 && pointer.dy == 127 && pointer.buttons == 5 &&
        pointer.wheel == 0);
    assert(usb_decode_boot_mouse(report, 4, &pointer) && pointer.wheel == -2);
    const unsigned char wheel_layout[] = {0x05, 1,    0x09, 2,    0xa1, 1,    0x09, 1,    0xa1, 0,    0x05, 9,    0x19,
                                          1,    0x29, 3,    0x15, 0,    0x25, 1,    0x95, 3,    0x75, 1,    0x81, 2,
                                          0x95, 1,    0x75, 5,    0x81, 1,    0x05, 1,    0x09, 0x30, 0x09, 0x31, 0x09,
                                          0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 8,    0x95, 3,    0x81, 6,    0xc0, 0xc0};
    assert(usb_mouse_wheel_layout(wheel_layout, sizeof(wheel_layout)));
    assert(!usb_mouse_wheel_layout(wheel_layout, sizeof(wheel_layout) - 5));
    struct usb_mouse_layout layout;
    assert(usb_parse_mouse_report(wheel_layout, sizeof(wheel_layout), &layout));
    assert(
        usb_decode_mouse_report(&layout, report, sizeof(report), &pointer) && pointer.dx == -128 && pointer.dy == 127 &&
        pointer.wheel == -2 && pointer.buttons == 5);
    unsigned char extended[] = {0x05, 1,    0x09, 2,    0xa1, 1,  0x85, 7, 0x09, 1,    0xa1, 0,    0x05, 9,
                                0x19, 1,    0x29, 5,    0x15, 0,  0x25, 1, 0x95, 5,    0x75, 1,    0x81, 2,
                                0x95, 1,    0x75, 3,    0x81, 1,  0x05, 1, 0x09, 0x30, 0x09, 0x31, 0x16, 0,
                                0x80, 0x26, 0xff, 0x7f, 0x75, 16, 0x95, 2, 0x81, 6,    0x09, 0x38, 0x15, 0x81,
                                0x25, 0x7f, 0x75, 8,    0x95, 1,  0x81, 6, 0xc0, 0xc0};
    unsigned char extended_report[] = {7, 0x15, 0, 0x80, 0xff, 0x7f, 0xff};
    assert(usb_parse_mouse_report(extended, sizeof(extended), &layout));
    assert(usb_decode_mouse_report(&layout, extended_report, sizeof(extended_report), &pointer));
    assert(pointer.dx == -32768 && pointer.dy == 32767 && pointer.wheel == -1 && pointer.buttons == 0x15);
    assert(!usb_decode_mouse_report(&layout, extended_report, sizeof(extended_report) - 1, &pointer));
    extended_report[0] = 8;
    assert(!usb_decode_mouse_report(&layout, extended_report, sizeof(extended_report), &pointer));
    uint32_t hid_random = 0x432173;
    for (unsigned i = 0; i < 50000; ++i) {
        hid_random = hid_random * 1664525u + 1013904223u;
        unsigned at = hid_random % sizeof(extended);
        extended[at] ^= (unsigned char)(1u << (i % 8));
        if (usb_parse_mouse_report(extended, sizeof(extended), &layout)) {
            (void)usb_decode_mouse_report(&layout, extended_report, sizeof(extended_report), &pointer);
        }
        extended[at] ^= (unsigned char)(1u << (i % 8));
    }
    puts("PASS: bounded HID relative mouse reports, five buttons, report ID, 16-bit axes and 50000 mutations");
    unsigned char nkro[] = {0x05, 1, 0x09, 6, 0xa1, 1, 0x85, 2, 0x05, 7,  0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1,
                            0x75, 1, 0x95, 8, 0x81, 2, 0x19, 4, 0x29, 19, 0x75, 1,    0x95, 16,   0x81, 2, 0xc0};
    struct usb_keyboard_layout keyboard_layout;
    unsigned char keys[32], nkro_report[] = {2, 0x02, 0xff, 0x81};
    assert(usb_parse_keyboard_report(nkro, sizeof(nkro), &keyboard_layout));
    assert(usb_decode_keyboard_report(&keyboard_layout, nkro_report, sizeof(nkro_report), keys));
    assert(keys[0] == 0xf0 && keys[1] == 0x1f && keys[2] == 0x08 && keys[28] == 2);
    assert(!usb_decode_keyboard_report(&keyboard_layout, nkro_report, sizeof(nkro_report) - 1, keys));
    nkro_report[0] = 3;
    assert(!usb_decode_keyboard_report(&keyboard_layout, nkro_report, sizeof(nkro_report), keys));
    assert(!usb_parse_keyboard_report(nkro, sizeof(nkro) - 1, &keyboard_layout));
    for (unsigned i = 0; i < 50000; ++i) {
        hid_random = hid_random * 1664525u + 1013904223u;
        unsigned at = hid_random % sizeof(nkro);
        nkro[at] ^= (unsigned char)(1u << (i % 8));
        if (usb_parse_keyboard_report(nkro, sizeof(nkro), &keyboard_layout)) {
            (void)usb_decode_keyboard_report(&keyboard_layout, nkro_report, sizeof(nkro_report), keys);
        }
        nkro[at] ^= (unsigned char)(1u << (i % 8));
    }
    puts("PASS: HID NKRO bitmap with ten simultaneous keys and modifiers, report ID and 50000 mutations");
    unsigned char hub_desc[] = {11, 0x29, 8, 0x21, 0, 10, 0, 0, 0, 0xff, 0xff};
    struct usb2_hub hub;
    assert(
        usb_parse_hub(hub_desc, sizeof(hub_desc), &hub) && hub.ports == 8 && hub.power_ms_units == 10 &&
        hub.tt_think == 1);
    assert(!usb_parse_hub(hub_desc, sizeof(hub_desc) - 1, &hub));
    hub_desc[2] = 16;
    assert(!usb_parse_hub(hub_desc, sizeof(hub_desc), &hub));
    const unsigned char hub_config[] = {9, 2, 25, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0,
                                        1, 9, 0,  0, 0, 7, 5, 0x81, 3,  2, 0, 20};
    assert(usb_hub_endpoint(hub_config, sizeof(hub_config), &key) && key.endpoint == 0x81 && key.packet == 2);
    assert(!usb_hub_endpoint(keyboard, sizeof(keyboard), &key));
    uint32_t random = 0x51913;
    for (unsigned i = 0; i < 2000; ++i) {
        random = random * 1664525u + 1013904223u;
        unsigned at = random % 32;
        unsigned char old = config[at];
        config[at] ^= (unsigned char)(1u << (i % 8));
        (void)usb_parse_configuration(config, 32, &info);
        config[at] = old;
    }
    puts(
        "PASS: USB device/configuration/BOT descriptor bounds, truncated/malformed chains, interface counts and 2000 mutations");
}
static void ecm_tests(void)
{
    unsigned char descriptors[] = {
        9, 2,    0,    0,    2,    1,  0, 0x80, 50,   9,    4,  0, 0, 1,  2, 6,    0,    0,    5, 0x24,
        0, 0x10, 0x01, 5,    0x24, 6,  0, 1,    13,   0x24, 15, 4, 0, 0,  0, 0,    0xea, 0x05, 0, 0,
        0, 7,    5,    0x83, 3,    16, 0, 16,   9,    4,    1,  0, 0, 10, 0, 0,    0,    9,    4, 1,
        1, 2,    10,   0,    0,    0,  7, 5,    0x81, 2,    0,  2, 0, 7,  5, 0x02, 2,    0,    2, 0,
    };
    descriptors[2] = sizeof(descriptors);
    struct usb_device_info info = {.speed = 3};
    assert(usb_parse_configuration(descriptors, sizeof(descriptors), &info));
    assert(
        !info.mass_storage && info.ecm.alternate == 1 && info.ecm.mac_index == 4 && info.ecm.notify == 0x83 &&
        info.ecm.control_interface == 0 && info.ecm.data_interface == 1 && info.ecm.bulk_in == 0x81 &&
        info.ecm.bulk_out == 2 && info.ecm.in_packet == 512 && info.ecm.out_packet == 512 &&
        info.ecm.max_segment == 1514);
    descriptors[27] = 2; /* Broken association to a nonexistent data interface. */
    assert(usb_parse_configuration(descriptors, sizeof(descriptors), &info) && !info.ecm.alternate);
    unsigned char text[] = {26, 3,   '0', 0,   '2', 0,   '1', 0,   'A', 0,   '2', 0,   'b',
                            0,  'c', 0,   'D', 0,   '4', 0,   '5', 0,   '6', 0,   '7', 0};
    unsigned char mac[6];
    assert(usb_ecm_mac(text, sizeof(text), mac) && !memcmp(mac, "\x02\x1a\x2b\xcd\x45\x67", 6));
    text[4] = '3';
    assert(!usb_ecm_mac(text, sizeof(text), mac) && mac[0] == 2);
    assert(!usb_ecm_mac(text, sizeof(text) - 1, mac));
    puts("PASS: USB CDC ECM control/data association, alternate endpoints and MAC string validation.");
}
int main(void)
{
    observer_tests();
    dt_tests();
    ring_tests();
    descriptor_tests();
    ecm_tests();
    return 0;
}
