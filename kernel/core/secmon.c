/* Runtime security monitor (task 597). Kernel tracepoints report events
 * through secmon_report(); lib/secmon.c applies the rules and each alert
 * becomes a UOS_AUDIT_ALERT record (argument: rule | detail << 8). Exec,
 * file, privilege and network events are also flight tracepoints, so
 * tracing scripts can watch them. `secmon` shows counters and recent
 * alerts; on by default. */
#include "secmon.h"
#include "console.h"
#include "flight.h"
#include "irq.h"
#include "security_audit.h"
#include "cpu.h"
#include "user_security.h"

enum { RECENT = 8 };
static struct secmon_state state;
static bool disabled;
static unsigned busy;
static uint64_t events, dropped;
static struct {
    struct secmon_alert alert;
    uint64_t ms;
} recent[RECENT];
static unsigned recent_next;

static const unsigned flight_kinds[SECMON_KINDS] = {
    [SECMON_EXEC] = FLIGHT_EXEC, [SECMON_FILE] = FLIGHT_FILE, [SECMON_PRIV] = FLIGHT_PRIV, [SECMON_NET] = FLIGHT_NET};

bool secmon_active(void) { return !__atomic_load_n(&disabled, __ATOMIC_RELAXED) || flight_active(); }

void secmon_report(struct secmon_event *e)
{
    uint64_t hz = timer_frequency(), tick = timer_ticks();
    e->now_ms = hz ? tick * 1000 / hz : 0;
    if (flight_active() && flight_kinds[e->kind % SECMON_KINDS]) {
        flight_record(flight_kinds[e->kind], tick, e->pid, e->value, 0);
    }
    if (__atomic_load_n(&disabled, __ATOMIC_RELAXED)) { return; }
    struct secmon_alert alert;
    uint64_t flags = irq_save();
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) { /* another CPU is in the rules */
        irq_restore(flags);
        __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    ++events;
    bool raised = secmon_observe(&state, e, &alert);
    if (raised) {
        recent[recent_next % RECENT].alert = alert;
        recent[recent_next % RECENT].ms = e->now_ms;
        ++recent_next;
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    irq_restore(flags);
    if (raised) { audit_record(UOS_AUDIT_ALERT, alert.pid, alert.uid, alert.rule | alert.detail << 8); }
}

bool secmon_command(const char *line)
{
    const char *p = line, *word = "secmon";
    while (*word && *p == *word) {
        ++p;
        ++word;
    }
    if (*word || (*p && *p != ' ')) { return false; }
    while (*p == ' ') { ++p; }
    if (p[0] == 'o' && p[1] == 'n' && !p[2]) {
        __atomic_store_n(&disabled, false, __ATOMIC_RELAXED);
    } else if (p[0] == 'o' && p[1] == 'f' && p[2] == 'f' && !p[3]) {
        __atomic_store_n(&disabled, true, __ATOMIC_RELAXED);
    } else if (*p && !(p[0] == 'a' && p[1] == 'l')) {
        console_write("Usage: secmon [on | off | alerts]\n");
        return true;
    }
    uint64_t total = 0;
    for (unsigned r = 1; r <= SECMON_RULES; ++r) { total += state.alerts[r]; }
    console_write(disabled ? "SECMON off events=" : "SECMON on events=");
    console_u64(events);
    console_write(" dropped=");
    console_u64(dropped);
    console_write(" alerts=");
    console_u64(total);
    console_write("\n");
    for (unsigned r = 1; r <= SECMON_RULES; ++r) {
        if (!state.alerts[r]) { continue; }
        console_write("  ");
        console_write(secmon_rule_name(r));
        console_write("=");
        console_u64(state.alerts[r]);
        console_write("\n");
    }
    if (*p == 'a') {
        unsigned count = recent_next < RECENT ? recent_next : RECENT;
        for (unsigned i = recent_next - count; i != recent_next; ++i) {
            const struct secmon_alert *a = &recent[i % RECENT].alert;
            console_write("SECMON alert rule=");
            console_write(secmon_rule_name(a->rule));
            console_write(" pid=");
            console_u64(a->pid);
            console_write(" uid=");
            console_u64(a->uid);
            console_write(" detail=");
            console_u64(a->detail);
            console_write("\n");
        }
    }
    return true;
}
