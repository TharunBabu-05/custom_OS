/* This translation unit uses the Microsoft x64 calling convention. */
#include "x86_uefi.h"
#include <stddef.h>
#include <stdbool.h>

extern const unsigned char x86_payload[], x86_payload_end[];
extern const unsigned char *const x86_payload_address;
struct gop_info {
    uint32_t version, width, height, format, masks[4], stride;
};
struct gop_mode {
    uint32_t maximum, current;
    const struct gop_info *info;
    size_t bytes;
    uint64_t base, size;
};
struct gop {
    void *functions[3];
    const struct gop_mode *mode;
};
static uint64_t memory_map[8192];
static struct x86_efi_handoff handoff;

static void get_framebuffer(const struct efi_boot_services *boot)
{
    static const unsigned char guid[] = {0xde, 0xa9, 0x42, 0x90, 0xdc, 0x23, 0x38, 0x4a,
                                         0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a};
    struct gop *video = NULL;
    if (boot->locate(guid, NULL, (void **)&video) || !video || !video->mode) { return; }
    const struct gop_mode *mode = video->mode;
    const struct gop_info *info = mode->info;
    if (!info || mode->bytes < sizeof(*info) || !mode->base || !mode->size || info->format > 1 || !info->width ||
        !info->height || info->stride < info->width || info->height > mode->size / 4 / info->stride) {
        return;
    }
    handoff.framebuffer = mode->base;
    handoff.framebuffer_bytes = mode->size;
    handoff.width = info->width;
    handoff.height = info->height;
    handoff.stride = info->stride;
    handoff.format = info->format;
}

static void serial_error(const char *message)
{
    while (*message) {
        unsigned tries = 100000;
        uint8_t line;
        do {
            __asm__ volatile("inb %1,%0" : "=a"(line) : "Nd"((uint16_t)0x3fd));
        } while (!(line & 32) && --tries);
        if (!tries || line == 255) { return; }
        __asm__ volatile("outb %0,%1" ::"a"((uint8_t)*message++), "Nd"((uint16_t)0x3f8));
    }
}

efi_status efi_main(void *image, struct efi_system_table *table)
{
    const struct efi_boot_services *boot = table->boot;
    uint64_t base = X86_LOAD_BASE, arena = UINT64_C(0xbfffffff), trampoline = 0x8000, cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    size_t file = (uintptr_t)x86_payload_end - (uintptr_t)x86_payload;
    size_t length = X86_MEMORY_END - X86_LOAD_BASE, pages = (length + 4095) / 4096;
    if ((cr4 & (1 << 12)) || file > length || (uintptr_t)&handoff > UINT32_MAX - sizeof(handoff) ||
        (uintptr_t)memory_map > UINT32_MAX - sizeof(memory_map)) {
        efi_diagnostic(table, u"OurOS: unsupported paging, loader address, or kernel span.\r\n");
        return EFI_UNSUPPORTED;
    }
    efi_status result = boot->allocate(2, 2, pages, &base);
    if (result) {
        efi_diagnostic(table, u"OurOS: could not reserve kernel memory.\r\n");
        return result;
    }
    result = boot->allocate(1, 2, X86_ARENA_BYTES / 4096, &arena);
    if (result) {
        efi_diagnostic(table, u"OurOS: could not reserve the kernel RAM arena.\r\n");
        boot->release(base, pages);
        return result;
    }
    result = boot->allocate(2, 2, 1, &trampoline);
    if (result) {
        efi_diagnostic(table, u"OurOS: could not reserve the secondary CPU trampoline.\r\n");
        boot->release(arena, X86_ARENA_BYTES / 4096);
        boot->release(base, pages);
        return result;
    }
    unsigned char *kernel = (void *)(uintptr_t)base;
    for (size_t i = 0; i < file; ++i) { kernel[i] = x86_payload_address[i]; }
    for (size_t i = file; i < length; ++i) { kernel[i] = 0; }
    handoff.arena = arena;
    get_framebuffer(boot);
    handoff.device_path_bytes = efi_boot_path(boot, image, handoff.device_path);
    handoff.secure_boot = efi_secure_boot_state(table);
    uint64_t root = efi_acpi_root(table);
    for (unsigned retry = 0; retry < 3; ++retry) {
        struct efi_map map;
        result = efi_get_map(boot, memory_map, sizeof(memory_map), &map);
        if (result || (!retry && !acpi_read_pc(root, efi_map_acpi, &map, &handoff.platform))) {
            if (!retry) {
                efi_diagnostic(
                    table,
                    result ? u"OurOS: invalid or oversized UEFI memory map.\r\n"
                           : u"OurOS: invalid or absent PC ACPI tables.\r\n");
                boot->release(trampoline, 1);
                boot->release(arena, X86_ARENA_BYTES / 4096);
                boot->release(base, pages);
            } else {
                serial_error("OurOS: could not refresh UEFI memory map.\r\n");
            }
            return result ? result : EFI_UNSUPPORTED;
        }
        handoff.map = (uintptr_t)memory_map;
        handoff.map_bytes = map.bytes;
        handoff.descriptor_bytes = map.stride;
        result = boot->exit(image, map.key);
        if (!result) {
            typedef void (*kernel_entry)(const struct x86_efi_handoff *);
            ((kernel_entry)(uintptr_t)X86_EFI_ENTRY)(&handoff);
            __builtin_unreachable();
        }
        if (result != EFI_INVALID_PARAMETER) { break; }
    }
    serial_error("OurOS: ExitBootServices failed; firmware did not accept the current map key.\r\n");
    return result;
}
