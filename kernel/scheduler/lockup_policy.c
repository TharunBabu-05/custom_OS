/* Lockup detector policy (task 585): when a counter that should move has
 * been still for too long. No hardware access; tests/lockup_host.c. */
#include "lockup.h"

void lockup_watch_reset(struct lockup_watch *w) { *w = (struct lockup_watch){0}; }

enum lockup_verdict
lockup_observe(struct lockup_watch *w, uint64_t value, uint64_t now, uint64_t limit, uint64_t gap, uint64_t *stuck_for)
{
    if (stuck_for) { *stuck_for = 0; }
    if (!w->started || now < w->checked) {
        *w = (struct lockup_watch){.value = value, .since = now, .checked = now, .started = true};
        return LOCKUP_NONE;
    }
    bool stalled = now - w->checked > gap;
    w->checked = now;
    if (value != w->value) {
        uint64_t still = now - w->since;
        w->value = value;
        w->since = now;
        if (!w->reported) { return LOCKUP_NONE; }
        w->reported = false;
        if (stuck_for) { *stuck_for = still; }
        return LOCKUP_RECOVERED;
    }
    if (w->reported) { return LOCKUP_NONE; }
    if (stalled) {
        w->since = now;
        return LOCKUP_NONE;
    }
    if (now - w->since < limit) { return LOCKUP_NONE; }
    w->reported = true;
    if (stuck_for) { *stuck_for = now - w->since; }
    return LOCKUP_STUCK;
}
