/* CPU idle state governor (task 584). No hardware access. */
#include "idle_governor.h"

enum idle_state
idle_governor_choose(const struct idle_governor *g, uint64_t until_event, uint64_t residency, bool suspend_available)
{
    if (!suspend_available) { return IDLE_WFI; }
    uint64_t expected = g->samples ? g->predicted : until_event;
    if (until_event && until_event < expected) { expected = until_event; }
    return expected && expected >= residency ? IDLE_SUSPEND : IDLE_WFI;
}

void idle_governor_update(struct idle_governor *g, uint64_t measured)
{
    if (measured > IDLE_GOVERNOR_CAP) { measured = IDLE_GOVERNOR_CAP; }
    g->predicted = g->samples ? (7 * g->predicted + measured) / 8 : measured;
    ++g->samples;
}
