#ifndef OS_EXCEPTION_H
#define OS_EXCEPTION_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch.h"
void exception_dispatch(struct exception_frame *);
void exception_frame_fatal(const struct exception_frame *);
bool exception_command(const char *);
const char *exception_class(uint64_t esr);
/* Boot-CPU probe. The destination is written only after a successful device read. */
bool exception_mmio_read32(uintptr_t address, uint32_t *value);
bool exception_mmio_write32(uintptr_t address, uint32_t value);
#ifndef OUROS_ARCH_STUB
static inline bool exception_mmio_abort(const struct exception_frame *f, uintptr_t instruction, bool write)
{
    return f->elr == instruction && (f->esr >> 26 & 63) == 0x25 && (f->esr & 0x1ff) == (write ? 0x50u : 0x10u) &&
        ((f->esr & (1u << 10)) || f->far == f->x[0]);
}
#endif
#endif
