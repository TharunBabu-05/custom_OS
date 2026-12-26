/* CPU idle state governor (task 584): pure policy, tests/idle_governor_host.c.
 *
 * An idle CPU chooses WFI or the deeper PSCI CPU_SUSPEND standby state by
 * how long it expects to stay idle: the next event it knows of (its timer
 * deadline), capped by a running average of its recent idle periods. Times
 * are in microseconds. */
#ifndef OUROS_IDLE_GOVERNOR_H
#define OUROS_IDLE_GOVERNOR_H
#include <stdbool.h>
#include <stdint.h>

enum idle_state { IDLE_WFE, IDLE_WFI, IDLE_SUSPEND, IDLE_STATES };
enum {
    /* Expected idle length that makes CPU_SUSPEND worth its firmware call. */
    IDLE_SUSPEND_RESIDENCY_US = 1000,
    /* Longer samples count as this long, so one long sleep cannot keep the
     * average high after the CPU becomes busy. */
    IDLE_GOVERNOR_CAP = 1000000
};

struct idle_governor {
    uint64_t predicted;
    uint64_t samples;
};

/* until_event: microseconds to the next known event, 0 if unknown.
 * suspend_available: the firmware offers CPU_SUSPEND and the build uses it. */
enum idle_state
idle_governor_choose(const struct idle_governor *, uint64_t until_event, uint64_t residency, bool suspend_available);
/* Record an idle period that lasted measured microseconds. */
void idle_governor_update(struct idle_governor *, uint64_t measured);
#endif
