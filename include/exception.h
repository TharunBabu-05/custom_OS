#ifndef OS_EXCEPTION_H
#define OS_EXCEPTION_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch.h"
/* Returns the frame vectors.S restores (see arch_exception_return). */
struct exception_frame *exception_dispatch(struct exception_frame *);
struct exception_frame *arch_exception_return(struct exception_frame *);
bool arch_kernel_stack_command(const char *line);
/* A handler that parks in a kernel wait gives up the boot CPU's dispatch
 * slot (false) and takes it back when it resumes (true). */
void exception_dispatch_handoff(bool dispatch);
void exception_frame_fatal(const struct exception_frame *);
bool exception_command(const char *);
const char *exception_class(uint64_t esr);
/* Boot-CPU probe. The destination is written only after a successful device read. */
bool exception_mmio_read32(uintptr_t address, uint32_t *value);
bool exception_mmio_write32(uintptr_t address, uint32_t value);
#ifdef OUROS_ARCH_AARCH64_H /* AArch64 only */
static inline bool exception_mmio_abort(const struct exception_frame *f, uintptr_t instruction, bool write)
{
    return f->elr == instruction && (f->esr >> 26 & 63) == 0x25 && (f->esr & 0x1ff) == (write ? 0x50u : 0x10u) &&
        ((f->esr & (1u << 10)) || f->far == f->x[0]);
}
#endif
#endif
