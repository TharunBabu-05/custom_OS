#ifndef OUROS_BCM2836_IRQ_H
#define OUROS_BCM2836_IRQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BCM2836_LOCAL_BASE = 0x40000000ULL,
    BCM2836_LOCAL_SPAN = 0x1000U,
    BCM2836_CORE0_TIMER_IRQCNTL = 0x40U,
    BCM2836_CORE0_IRQ_PENDING = 0x60U,
    BCM2836_CNTPNSIRQ_BIT = 1U << 1,
    BCM2836_TIMER_IRQ_MASK = 0x0FU
};

struct bcm2836_irq_description {
    uint64_t base;
    uint32_t span;
    unsigned timer_irq;
};

struct bcm2836_irq_io {
    void *context;
    uint32_t (*read32)(void *context, unsigned offset);
    void (*write32)(void *context, unsigned offset, uint32_t value);
};

struct bcm2836_irq_state {
    bool attempted;
    bool ready;
    struct bcm2836_irq_description description;
    struct bcm2836_irq_io io;
};

bool bcm2836_irq_discover(const char *board, const void *dtb, size_t bytes,
                          struct bcm2836_irq_description *out);
bool bcm2836_irq_init(struct bcm2836_irq_state *state,
                      const struct bcm2836_irq_description *desc,
                      const struct bcm2836_irq_io *io);
bool bcm2836_irq_timer_enable(struct bcm2836_irq_state *state, bool enable);
bool bcm2836_irq_pending(const struct bcm2836_irq_state *state, uint32_t *pending_out);

#endif
