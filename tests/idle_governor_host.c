/* Host tests for the CPU idle governor (task 584). */
#include "host_assert.h"
#include "idle_governor.h"
#include <stdio.h>

enum { RESIDENCY = 1000 };

int main(void)
{
    struct idle_governor g = {0};
    /* With no history, the next known event decides. */
    assert(idle_governor_choose(&g, 5000, RESIDENCY, true) == IDLE_SUSPEND);
    assert(idle_governor_choose(&g, 500, RESIDENCY, true) == IDLE_WFI);
    /* No suspend state from the firmware or the build: always WFI. */
    assert(idle_governor_choose(&g, 5000, RESIDENCY, false) == IDLE_WFI);
    /* Short idle periods teach it to stay shallow even with a far event. */
    for (unsigned i = 0; i < 16; ++i) { idle_governor_update(&g, 100); }
    assert(g.predicted < RESIDENCY);
    assert(idle_governor_choose(&g, 1000000, RESIDENCY, true) == IDLE_WFI);
    /* Long periods bring the prediction back up within a few samples. */
    unsigned samples = 0;
    while (idle_governor_choose(&g, 1000000, RESIDENCY, true) != IDLE_SUSPEND) {
        idle_governor_update(&g, 500000);
        assert(++samples < 8);
    }
    assert(samples >= 1);
    /* A near event still overrides a long prediction. */
    assert(idle_governor_choose(&g, RESIDENCY - 1, RESIDENCY, true) == IDLE_WFI);
    assert(idle_governor_choose(&g, RESIDENCY, RESIDENCY, true) == IDLE_SUSPEND);
    /* An unknown next event (0) leaves the prediction to decide. */
    assert(idle_governor_choose(&g, 0, RESIDENCY, true) == IDLE_SUSPEND);
    struct idle_governor fresh = {0};
    assert(idle_governor_choose(&fresh, 0, RESIDENCY, true) == IDLE_WFI);
    /* The average neither overflows nor sticks at a huge sample. */
    idle_governor_update(&g, UINT64_MAX);
    assert(g.predicted <= IDLE_GOVERNOR_CAP);
    for (unsigned i = 0; i < 64; ++i) { idle_governor_update(&g, 10); }
    assert(g.predicted < RESIDENCY);
    puts(
        "PASS: idle governor: the next event and recent idle lengths choose WFI or CPU_SUSPEND; no suspend "
        "without firmware support.");
    return 0;
}
