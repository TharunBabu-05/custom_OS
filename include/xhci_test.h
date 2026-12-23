#ifndef OS_XHCI_TEST_H
#define OS_XHCI_TEST_H
#include "usb.h"
#include "block.h"
#define XHCI_RING_TRBS 256
#define XHCI_DRAIN_NOOPS (XHCI_RING_TRBS + 4)
#define XHCI_SCRATCHPADS 16
#define USB_CONFIGURATION_MAX 256
#define XHCI_KEY_TRBS 64
struct xhci_trb {
    uint32_t parameter_lo, parameter_hi, status, control;
};
struct xhci_test_memory {
    _Alignas(4096) struct xhci_trb command[XHCI_RING_TRBS];
    _Alignas(4096) volatile struct xhci_trb event[XHCI_RING_TRBS];
    _Alignas(64) uint64_t dcbaa[65];
    _Alignas(64) uint64_t scratch_array[XHCI_SCRATCHPADS];
    _Alignas(64) struct {
        uint64_t base;
        uint32_t size, reserved;
    } erst;
    _Alignas(4096) unsigned char scratch[XHCI_SCRATCHPADS][4096];
    _Alignas(4096) unsigned char input[4096];
    _Alignas(4096) volatile unsigned char output[4096];
    _Alignas(4096) struct xhci_trb ep0[XHCI_RING_TRBS];
    _Alignas(4096) unsigned char data[BLOCK_BATCH_SECTORS * 512];
    /* Fit the temporary keyboard rings in the alignment gap before bulk_in. */
    _Alignas(64) struct xhci_trb key_control[XHCI_KEY_TRBS], key_interrupt[XHCI_KEY_TRBS];
    _Alignas(64) unsigned char key_report[64];
    _Alignas(4096) struct xhci_trb bulk_in[XHCI_RING_TRBS], bulk_out[XHCI_RING_TRBS];
    _Alignas(64) unsigned char cbw[64], csw[64];
    _Alignas(64) struct xhci_trb mouse_control[XHCI_KEY_TRBS], mouse_interrupt[XHCI_KEY_TRBS];
    _Alignas(64) unsigned char mouse_report[64];
    _Alignas(64) volatile unsigned char mouse_output[2048];
    _Alignas(64) struct xhci_trb hub_control[XHCI_KEY_TRBS], hub_status[XHCI_KEY_TRBS];
    _Alignas(64) volatile unsigned char hub_output[2048];
    _Alignas(64) struct xhci_trb nested_control[XHCI_KEY_TRBS], nested_status[XHCI_KEY_TRBS];
    _Alignas(64) volatile unsigned char nested_output[2048];
};
struct xhci_test_io {
    struct xhci_observer observer;
    bool (*write32)(void *context, uint32_t offset, uint32_t value);
    bool (*map_dma)(void *context, const void *address, size_t length, uint64_t *bus);
    void (*barrier)(void *context);
    uint64_t (*ticks)(void *context);
    uint64_t hz;
};
enum xhci_test_result {
    XHCI_TEST_OK,
    XHCI_TEST_ARGUMENT,
    XHCI_TEST_LAYOUT,
    XHCI_TEST_DMA,
    XHCI_TEST_TIMEOUT,
    XHCI_TEST_IO,
    XHCI_TEST_EVENT,
    XHCI_TEST_USED,
    XHCI_TEST_LEGACY,
    XHCI_TEST_UNSUPPORTED,
    XHCI_TEST_STALL,
    XHCI_TEST_NO_BOT,
    XHCI_TEST_NO_PORT,
    XHCI_TEST_IRQ
};
enum xhci_test_phase {
    XHCI_PREFLIGHT,
    XHCI_HALT,
    XHCI_RESET,
    XHCI_SETUP,
    XHCI_START,
    XHCI_NOOP,
    XHCI_STOP,
    XHCI_DONE,
    XHCI_PORT,
    XHCI_SLOT,
    XHCI_ADDRESS,
    XHCI_DESCRIPTOR,
    XHCI_CONFIG,
    XHCI_STORAGE_CONFIG,
    XHCI_STORAGE_READY
};
struct xhci_test_state {
    bool attempted, halted, usb_requests;
    enum xhci_test_phase phase;
    unsigned scratchpads, completed, worker_completed;
    uint32_t last_status, last_event_type, last_completion;
    uint64_t command_dma, event_dma, last_pointer;
};
struct usb_ecm_info {
    uint8_t control_interface, data_interface, alternate, mac_index, notify, bulk_in, bulk_out;
    uint16_t max_segment, in_packet, out_packet;
    uint8_t mac[6];
    bool mac_valid;
};
struct usb_device_info {
    uint16_t vendor, product, usb_version, max_packet;
    uint8_t device_class, configurations, configuration, port, hub_port, slot, speed, interface_number, bulk_in,
        bulk_out, interfaces;
    uint8_t hub_route;
    uint16_t bulk_in_packet, bulk_out_packet;
    uint8_t bulk_in_burst, bulk_out_burst;
    bool identified, mass_storage, configured, uas_advertised;
    struct usb_ecm_info ecm;
};
struct xhci_accessory {
    unsigned port;
    bool keyboard, persistent;
};
static inline bool xhci_storage_candidate(const struct usb_port_snapshot *port)
{
    /* A low-speed device cannot have bulk endpoints. Speed can be zero before reset. */
    unsigned speed = (port->status >> 10) & 15;
    return (port->status & 1) &&
        ((port->protocol_major == 2 && speed <= 3 && speed != 2) ||
         (port->protocol_major == 3 && (speed == 0 || speed == 4)));
}
/* One shot. Caller reserves memory for the entire boot, including failures. */
enum xhci_test_result
xhci_ring_test(const struct xhci_test_io *io, struct xhci_test_memory *memory, struct xhci_test_state *state);
enum xhci_irq_mode { XHCI_IRQ_INTX, XHCI_IRQ_MSIX, XHCI_IRQ_DRAIN, XHCI_IRQ_MSI };
struct xhci_irq_probe {
    struct xhci_test_io io;
    uint32_t status, iman;
    bool (*wait)(void *, unsigned count);
    void *context;
    enum xhci_irq_mode mode;
    const volatile struct xhci_trb *events;
    uint64_t command_dma, event_dma;
    unsigned submitted, retired;
};
bool xhci_irq_prepare(
    struct xhci_irq_probe *, const struct xhci_test_io *, enum xhci_irq_mode, bool (*wait)(void *, unsigned),
    void *context);
bool xhci_irq_ack(void *);
enum xhci_test_result xhci_ring_irq_test(struct xhci_irq_probe *, struct xhci_test_memory *, struct xhci_test_state *);
enum xhci_test_result xhci_device_test(
    const struct xhci_test_io *io, struct xhci_test_memory *memory, struct xhci_test_state *state,
    struct usb_device_info *info);
enum xhci_test_result xhci_enumerate(
    const struct xhci_test_io *io, struct xhci_test_memory *memory, struct xhci_test_state *state,
    const struct xhci_snapshot *snapshot, unsigned *event_cursor, struct usb_device_info *info,
    struct block_device *storage, const struct xhci_accessory *accessory);
enum xhci_test_result xhci_accessory_test(
    const struct xhci_test_io *, struct xhci_test_memory *, struct xhci_test_state *, const struct xhci_accessory *);
enum xhci_test_result
xhci_keyboard_start(const struct xhci_test_io *, struct xhci_test_memory *, struct xhci_test_state *);
enum xhci_test_result xhci_storage_start(
    const struct xhci_test_io *io, struct xhci_test_memory *memory, struct xhci_test_state *state,
    struct usb_device_info *info, struct block_device *storage);
void xhci_storage_info(void);
void xhci_device_inventory(void);
void xhci_storage_ports(void);
unsigned xhci_storage_port(uintptr_t controller);
void xhci_report_ports(const struct xhci_observer *, const struct xhci_snapshot *);
void xhci_accessory_active(const struct xhci_accessory *);
void xhci_keyboard_enable(bool enabled, unsigned port);
void xhci_keyboard_info(void);
int xhci_keyboard_getc(void);
void xhci_pointer_enable(bool enabled, unsigned port);
void xhci_desktop_input(void);
void xhci_pointer_info(void);
struct usb_pointer_event {
    int dx, dy, wheel;
    unsigned buttons;
};
struct usb_hid_field {
    uint16_t bit;
    uint8_t width;
    bool signed_value;
};
struct usb_mouse_layout {
    struct usb_hid_field x, y, wheel, buttons[16];
    uint16_t bits;
    uint8_t report_id;
};
struct usb_keyboard_layout {
    uint16_t offsets[256]; /* zero = absent, otherwise bit offset plus one */
    uint16_t bits;
    uint8_t report_id;
};
bool usb_parse_mouse_report(const unsigned char *, size_t, struct usb_mouse_layout *);
bool usb_decode_mouse_report(
    const struct usb_mouse_layout *, const unsigned char *, size_t, struct usb_pointer_event *);
bool usb_parse_keyboard_report(const unsigned char *, size_t, struct usb_keyboard_layout *);
bool usb_decode_keyboard_report(const struct usb_keyboard_layout *, const unsigned char *, size_t, unsigned char[32]);
bool xhci_pointer_get(struct usb_pointer_event *);
#ifdef OUROS_PI5
void pi5_usb_accessory(uintptr_t dtb, uintptr_t uart, unsigned host, const struct xhci_accessory *);
#endif
struct usb_boot_keyboard {
    uint8_t interface, endpoint, interval;
    uint16_t packet, report_bytes;
};
struct usb2_hub {
    uint8_t ports, power_ms_units, tt_think;
    uint16_t characteristics;
};
bool usb_parse_hub(const unsigned char *, size_t, struct usb2_hub *);
bool usb_hub_endpoint(const unsigned char *, size_t, struct usb_boot_keyboard *);
bool usb_find_boot_keyboard(const unsigned char *, size_t, struct usb_boot_keyboard *);
bool usb_find_boot_mouse(const unsigned char *, size_t, struct usb_boot_keyboard *);
bool usb_find_report_hid(const unsigned char *, size_t, struct usb_boot_keyboard *);
bool usb_decode_boot_mouse(const unsigned char *, size_t, struct usb_pointer_event *);
bool usb_mouse_wheel_layout(const unsigned char *, size_t);
bool xhci_storage_check(void);
#ifndef OUROS_PI5
bool xhci_storage_irq_prepare(uintptr_t controller);
bool xhci_storage_irq_enable(void);
bool xhci_storage_irq_disable(void);
bool xhci_storage_irq_finish(unsigned *events);
bool xhci_storage_irq_ack(void *context);
void platform_usb_storage_irq_check(uintptr_t dtb, const char *affinity);
#endif
enum block_result xhci_storage_quiesce(void);
bool xhci_storage_disconnected(void);
void xhci_storage_forget(void);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
bool qemu_usb_storage_detach(void);
#endif
bool usb_parse_device(const unsigned char *data, size_t length, struct usb_device_info *info);
bool usb_parse_configuration(const unsigned char *data, size_t length, struct usb_device_info *info);
bool usb_ecm_mac(const unsigned char *descriptor, size_t length, uint8_t mac[6]);
void usb_device_report(const struct usb_device_info *info);
const char *xhci_test_error(enum xhci_test_result result);
void xhci_test_report(enum xhci_test_result result, const struct xhci_test_state *state);
void platform_usb_test(uintptr_t dtb, uintptr_t uart_base);
void platform_usb_irq_test(uintptr_t dtb, const char *affinity, enum xhci_irq_mode);
void platform_usb_enumerate(uintptr_t dtb, uintptr_t uart_base);
bool platform_usb_storage_attach(uintptr_t dtb, uintptr_t uart_base, struct block_device *device);
bool usb_storage_attach(struct block_device *device);
void usb_storage_info(void);
/* Live BCM2712 BAR2/remap decoder; does not write PCIe registers. */
struct pi5_dma_window {
    uint64_t cpu, bus, size;
    uint32_t bar_lo, bar_hi, remap_lo, remap_hi;
};
bool pi5_dma_window_read(const struct xhci_observer *bridge, struct pi5_dma_window *out);
bool pi5_dma_address(const struct pi5_dma_window *window, uint64_t physical, size_t length, uint64_t *bus);
bool pi5_dma_description(const void *dtb, size_t available);
#endif
