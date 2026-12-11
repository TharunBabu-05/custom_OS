#include "bcm2836_irq.h"

static bool same_str(const char *a, const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

bool bcm2836_irq_discover(const char *board, const void *dtb, size_t bytes,
                          struct bcm2836_irq_description *out)
{
    (void)dtb;
    (void)bytes;
    if (!out || !same_str(board, "rpi_zero2w")) {
        return false;
    }
    *out = (struct bcm2836_irq_description){
        .base = BCM2836_LOCAL_BASE,
        .span = BCM2836_LOCAL_SPAN,
        .timer_irq = 30u
    };
    return true;
}

bool bcm2836_irq_init(struct bcm2836_irq_state *state,
                      const struct bcm2836_irq_description *desc,
                      const struct bcm2836_irq_io *io)
{
    if (!state || !desc || !io || !io->read32 || !io->write32 || desc->span < 0x100u) {
        return false;
    }
    state->attempted = true;
    state->ready = false;
    state->description = *desc;
    state->io = *io;

    uint32_t ctl = state->io.read32(state->io.context, BCM2836_CORE0_TIMER_IRQCNTL);
    state->io.write32(state->io.context, BCM2836_CORE0_TIMER_IRQCNTL,
                      ctl & ~BCM2836_TIMER_IRQ_MASK);
    state->ready = true;
    return true;
}

bool bcm2836_irq_timer_enable(struct bcm2836_irq_state *state, bool enable)
{
    if (!state || !state->ready || !state->io.read32 || !state->io.write32) {
        return false;
    }
    uint32_t ctl = state->io.read32(state->io.context, BCM2836_CORE0_TIMER_IRQCNTL);
    if (enable) { ctl |= BCM2836_CNTPNSIRQ_BIT; }
    else { ctl &= ~BCM2836_CNTPNSIRQ_BIT; }
    state->io.write32(state->io.context, BCM2836_CORE0_TIMER_IRQCNTL, ctl);
    uint32_t readback = state->io.read32(state->io.context, BCM2836_CORE0_TIMER_IRQCNTL);
    return ((readback & BCM2836_CNTPNSIRQ_BIT) != 0) == enable;
}

bool bcm2836_irq_pending(const struct bcm2836_irq_state *state, uint32_t *pending_out)
{
    if (!state || !state->ready || !pending_out || !state->io.read32) {
        return false;
    }
    *pending_out = state->io.read32(state->io.context, BCM2836_CORE0_IRQ_PENDING);
    return true;
}
