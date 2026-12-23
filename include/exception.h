#ifndef OS_EXCEPTION_H
#define OS_EXCEPTION_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
struct exception_frame {
    uint64_t x[31], elr, spsr, esr, far, vector;
};
_Static_assert(sizeof(struct exception_frame) == 288, "vector frame size");
_Static_assert(offsetof(struct exception_frame, elr) == 248, "vector ELR offset");
void exception_dispatch(struct exception_frame *);
void exception_frame_fatal(const struct exception_frame *);
bool exception_command(const char *);
const char *exception_class(uint64_t esr);
/* Boot-CPU probe. The destination is written only after a successful device read. */
bool exception_mmio_read32(uintptr_t address, uint32_t *value);
bool exception_mmio_write32(uintptr_t address, uint32_t value);
static inline bool exception_mmio_abort(const struct exception_frame *f, uintptr_t instruction, bool write)
{
    return f->elr == instruction && (f->esr >> 26 & 63) == 0x25 && (f->esr & 0x1ff) == (write ? 0x50u : 0x10u) &&
        ((f->esr & (1u << 10)) || f->far == f->x[0]);
}
#endif
