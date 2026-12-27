/* Runtime security monitor rules (task 597); see include/secmon.h. Rate
 * rules keep a window per process in a small table that evicts the least
 * recently seen entry, and each fires once per window. */
#include "secmon.h"

static const char *const names[SECMON_RULES + 1] = {
    "none",          "net-shell", "tmp-exec",  "priv-escalation", "accounts-read", "boot-write", "audit-tamper",
    "foreign-debug", "port-scan", "fork-bomb", "low-port",        "sandbox-probe", "login-guess"};

const char *secmon_rule_name(unsigned rule) { return rule <= SECMON_RULES ? names[rule] : "?"; }

static bool prefix(const char *path, const char *start)
{
    while (*start && *path == *start) {
        ++path;
        ++start;
    }
    return !*start;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* Upper-cased base name equality, so "/boot/shell.elf" matches too. */
static bool image_is(const char *path, const char *name)
{
    const char *base = path;
    for (const char *c = path; *c; ++c) {
        if (*c == '/') { base = c + 1; }
    }
    while (*base && *name) {
        char c = *base >= 'a' && *base <= 'z' ? (char)(*base - 32) : *base;
        if (c != *name) { return false; }
        ++base;
        ++name;
    }
    return !*base && !*name;
}

static bool shell_image(const char *path)
{
    return image_is(path, "SHELL.ELF") || image_is(path, "ULUA.ELF") || image_is(path, "FORTH.ELF") ||
        image_is(path, "UMUX.ELF");
}

static unsigned tracked(struct secmon_state *s, uint64_t pid, uint64_t now)
{
    unsigned oldest = 0;
    for (unsigned i = 0; i < SECMON_TRACKED; ++i) {
        if (s->tracked[i].pid == pid) {
            s->tracked[i].last_ms = now;
            return i;
        }
        if (s->tracked[i].last_ms < s->tracked[oldest].last_ms) { oldest = i; }
    }
    s->tracked[oldest] = (__typeof__(s->tracked[0])){
        .pid = pid, .last_ms = now, .scan_start = now, .bomb_start = now, .probe_start = now};
    return oldest;
}

/* Count an event in a window; true the first time the window passes limit. */
static bool burst(uint64_t now, uint64_t *start, unsigned *count, bool *fired, unsigned limit, uint64_t window)
{
    if (now - *start > window) {
        *start = now;
        *count = 0;
        *fired = false;
    }
    if (++*count < limit || *fired) { return false; }
    *fired = true;
    return true;
}

static unsigned rule_for(struct secmon_state *s, const struct secmon_event *e, uint64_t *detail)
{
    bool root = (e->flags & SECMON_ROOT) != 0, service = (e->flags & SECMON_SERVICE) != 0;
    bool refused = (e->flags & SECMON_REFUSED) != 0;
    switch (e->kind) {
        case SECMON_EXEC:
            if (service && shell_image(e->path)) { return SECMON_RULE_NET_SHELL; }
            if (prefix(e->path, "/tmp/")) { return SECMON_RULE_TMP_EXEC; }
            return 0;
        case SECMON_FILE: {
            bool changes = (e->value & (SECMON_WRITE | SECMON_CREATE)) != 0;
            *detail = e->value;
            if (same(e->path, "/data/.audit") && changes) { return SECMON_RULE_AUDIT_TAMPER; }
            if (same(e->path, "/data/.passwd") && (!root || service)) { return SECMON_RULE_ACCOUNTS_READ; }
            if ((same(e->path, "/boot") || prefix(e->path, "/boot/")) && changes && (!root || service)) {
                return SECMON_RULE_BOOT_WRITE;
            }
            return 0;
        }
        case SECMON_PRIV: *detail = e->value; return refused || (!root && !e->value) ? SECMON_RULE_PRIV_ESCALATION : 0;
        case SECMON_DEBUG: *detail = e->value; return refused ? SECMON_RULE_FOREIGN_DEBUG : 0;
        case SECMON_NET: {
            *detail = e->value;
            if (e->detail == SECMON_LISTEN) { return !root && e->value < 1024 ? SECMON_RULE_LOW_PORT : 0; }
            if (e->detail != SECMON_CONNECT) { return 0; }
            unsigned i = tracked(s, e->pid, e->now_ms);
            if (e->now_ms - s->tracked[i].scan_start > SECMON_SCAN_MS) {
                s->tracked[i].scan_start = e->now_ms;
                s->tracked[i].port_count = 0;
                s->tracked[i].scan_fired = false;
            }
            for (unsigned p = 0; p < s->tracked[i].port_count; ++p) {
                if (s->tracked[i].ports[p] == (uint16_t)e->value) { return 0; }
            }
            if (s->tracked[i].port_count < SECMON_SCAN_PORTS) {
                s->tracked[i].ports[s->tracked[i].port_count++] = (uint16_t)e->value;
            }
            if (s->tracked[i].port_count < SECMON_SCAN_PORTS || s->tracked[i].scan_fired) { return 0; }
            s->tracked[i].scan_fired = true;
            return SECMON_RULE_PORT_SCAN;
        }
        case SECMON_SPAWN: {
            /* Fast creation alone is a build or a benchmark; a bomb keeps
             * its children and runs into the process limits. */
            if (!refused) { return 0; }
            unsigned i = tracked(s, e->pid, e->now_ms);
            *detail = SECMON_BOMB_REFUSALS;
            return burst(
                       e->now_ms, &s->tracked[i].bomb_start, &s->tracked[i].spawns, &s->tracked[i].bomb_fired,
                       SECMON_BOMB_REFUSALS, SECMON_BOMB_MS)
                ? SECMON_RULE_FORK_BOMB
                : 0;
        }
        case SECMON_DENIAL: {
            unsigned i = tracked(s, e->pid, e->now_ms);
            *detail = SECMON_PROBE_DENIALS;
            return burst(
                       e->now_ms, &s->tracked[i].probe_start, &s->tracked[i].denials, &s->tracked[i].probe_fired,
                       SECMON_PROBE_DENIALS, SECMON_PROBE_MS)
                ? SECMON_RULE_SANDBOX_PROBE
                : 0;
        }
        case SECMON_AUTH: {
            if (!refused) { return 0; }
            *detail = SECMON_GUESSES;
            return burst(e->now_ms, &s->guess_start, &s->guesses, &s->guess_fired, SECMON_GUESSES, SECMON_GUESS_MS)
                ? SECMON_RULE_LOGIN_GUESS
                : 0;
        }
        default: return 0;
    }
}

bool secmon_observe(struct secmon_state *s, const struct secmon_event *e, struct secmon_alert *out)
{
    uint64_t detail = 0;
    unsigned rule = rule_for(s, e, &detail);
    if (!rule) { return false; }
    ++s->alerts[rule];
    *out = (struct secmon_alert){rule, e->uid, e->pid, detail};
    return true;
}
