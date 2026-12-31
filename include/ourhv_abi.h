#ifndef OUROS_OURHV_ABI_H
#define OUROS_OURHV_ABI_H
#include <stdint.h>

enum { UOS_IOCTL_HV = 32, UOS_HV_TRANSFER = 384, UOS_HV_PAGE = 4096 };
enum uos_hv_operation {
    HV_CREATE = 1,
    HV_DESTROY,
    HV_MAP,
    HV_READ,
    HV_WRITE,
    HV_GET_REGS,
    HV_SET_REGS,
    HV_RUN,
    HV_ROUND,
    HV_EVENT,
    HV_DISK,
    HV_CONSOLE_IN,
    HV_CONSOLE_OUT,
    HV_SAVE,
    HV_LOAD,
    HV_MERGE,
    HV_MERGE_PROCESSES,
    HV_FDT,
    HV_NET_ENABLE,
    HV_NET_PUSH,
    HV_NET_POP,
    HV_LOAD_SEGMENT,
    HV_NET_LINK,
    HV_DISK_OVERLAY,
    HV_CHECKPOINT_INFO,
    HV_GROUP_JOIN,
    HV_GROUP_ROUND,
    HV_GROUP_INFO,
    HV_LOAD_PORTABLE,
    HV_RNG_ENABLE,
    HV_EXPORT_BOOT_BASE
};
enum { HV_HARDWARE_VERSION = 1, HV_GROUP_MAX_WEIGHT = 16, HV_MAX_VCPUS = 4 };
enum { HV_DEVICE_CONSOLE = 1, HV_DEVICE_BLOCK = 2, HV_DEVICE_NETWORK = 4, HV_DEVICE_ENTROPY = 8 };
struct uos_hv_inventory {
    uint64_t version, pages, page_limit, vcpus, device_limit, devices, disk_bytes;
    unsigned char disk_sha256[32], base_sha256[32];
};
enum { HV_RAM_READ = 1, HV_RAM_WRITE = 2, HV_RAM_EXEC = 4, HV_RAM_GUEST_MMU = 8 };
enum { HV_EXIT_BUDGET = 1, HV_EXIT_HVC, HV_EXIT_WAIT, HV_EXIT_MMIO, HV_EXIT_FAULT, HV_EXIT_HALT };
enum {
    HV_GICD = 0x08000000,
    HV_GICC = 0x08010000,
    HV_UART = 0x09000000,
    HV_BLK = 0x0a000000,
    HV_CONSOLE = 0x0a000200,
    HV_NET = 0x0a000400,
    HV_RNG = 0x0a000600,
    HV_IRQ_TIMER = 27,
    HV_IRQ_BLOCK = 48,
    HV_IRQ_CONSOLE = 49,
    HV_IRQ_NET = 50,
    HV_IRQ_RNG = 51,
    HV_FRAME_MAX = 1514
};

struct uos_hv_regs {
    uint64_t x[31], pc, pstate, sp0, sp1;
};
struct uos_hv_event {
    uint64_t reason, pc, esr, ipa, value;
};
struct uos_hv_call {
    uint64_t op, handle, a, b, c;
    union {
        unsigned char raw[UOS_HV_TRANSFER];
        struct uos_hv_regs regs;
        struct uos_hv_event event;
    } data;
};
_Static_assert(sizeof(struct uos_hv_call) == 424, "OurHV ioctl ABI");
#endif
