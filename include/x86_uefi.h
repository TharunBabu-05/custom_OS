#ifndef OUROS_X86_UEFI_H
#define OUROS_X86_UEFI_H
#include <stdint.h>

#define X86_LOAD_BASE UINT64_C(0x100000)
#define X86_ARENA_BASE UINT64_C(0x1000000)
#define X86_ARENA_BYTES UINT64_C(0x6000000)
#define X86_EFI_MAGIC UINT32_C(0x46494558)

struct x86_efi_handoff {
    uint64_t map,map_bytes,descriptor_bytes;
    uint64_t arena;
    uint64_t framebuffer,framebuffer_bytes;
    uint32_t width,height,stride,format;
};

struct x86_efi_descriptor {
    uint32_t type,pad;
    uint64_t physical,virtual_address,pages,attributes;
};
#endif
