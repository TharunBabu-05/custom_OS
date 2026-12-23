#ifndef OUROS_PC_STORAGE_H
#define OUROS_PC_STORAGE_H
#include "block.h"
#include "x86_uefi.h"
enum { X86_STORAGE_PDPT_SLOT = 5 };

bool x86_pc_storage_attach(
    const struct x86_efi_handoff *, uint64_t (*clock_us)(void), struct block_device *, bool *required);
#endif
