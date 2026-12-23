#ifndef OUROS_X86_UEFI_H
#define OUROS_X86_UEFI_H
#include "acpi.h"
#include "uefi_loader.h"

#define X86_LOAD_BASE UINT64_C(0x100000)
#define X86_ARENA_BASE UINT64_C(0x1000000)
#define X86_ARENA_BYTES UINT64_C(0x6000000)
#define X86_EFI_MAGIC UINT32_C(0x46494558)

struct x86_efi_handoff {
    uint64_t map, map_bytes, descriptor_bytes;
    uint64_t arena;
    uint64_t framebuffer, framebuffer_bytes;
    uint32_t width, height, stride, format;
    uint32_t device_path_bytes;
    uint32_t secure_boot;
    unsigned char device_path[EFI_DEVICE_PATH_CAPACITY];
    struct acpi_pc platform;
};
#endif
