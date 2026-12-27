#ifndef OUROS_SECMON_H
#define OUROS_SECMON_H
/* Runtime security monitor rules (task 597). The kernel reports exec,
 * file access, privilege changes, network connections, process creation,
 * sandbox denials and logins; secmon_observe() applies twelve rules and
 * returns an alert for the audit log. Pure: no kernel state. */
#include <stdbool.h>
#include <stdint.h>

enum secmon_kind {
    SECMON_EXEC, /* path: the new image */
    SECMON_FILE, /* path: absolute; value: SECMON_READ/WRITE/CREATE bits */
    SECMON_PRIV, /* value: the effective UID asked for */
    SECMON_NET, /* value: port; detail: SECMON_LISTEN or SECMON_CONNECT */
    SECMON_SPAWN, /* pid created a process; SECMON_REFUSED when capacity refused it */
    SECMON_DENIAL, /* an unveil or syscall-filter refusal */
    SECMON_AUTH, /* a login attempt; flags SECMON_REFUSED when it failed */
    SECMON_DEBUG, /* a debugger call on value; SECMON_REFUSED when not its child */
    SECMON_KINDS
};
enum { SECMON_READ = 1, SECMON_WRITE = 2, SECMON_CREATE = 4 };
enum { SECMON_LISTEN = 1, SECMON_CONNECT = 2 };
enum {
    SECMON_SERVICE = 1, /* the nearest ancestor holding a network socket is not the SSH server */
    SECMON_ROOT = 2, /* effective UID 0 */
    SECMON_REFUSED = 4
};
enum {
    SECMON_RULE_NET_SHELL = 1,
    SECMON_RULE_TMP_EXEC,
    SECMON_RULE_PRIV_ESCALATION,
    SECMON_RULE_ACCOUNTS_READ,
    SECMON_RULE_BOOT_WRITE,
    SECMON_RULE_AUDIT_TAMPER,
    SECMON_RULE_FOREIGN_DEBUG,
    SECMON_RULE_PORT_SCAN,
    SECMON_RULE_FORK_BOMB,
    SECMON_RULE_LOW_PORT,
    SECMON_RULE_SANDBOX_PROBE,
    SECMON_RULE_LOGIN_GUESS,
    SECMON_RULES = SECMON_RULE_LOGIN_GUESS
};
enum {
    SECMON_TRACKED = 16,
    SECMON_SCAN_PORTS = 8,
    SECMON_SCAN_MS = 2000,
    SECMON_BOMB_REFUSALS = 5,
    SECMON_BOMB_MS = 1000,
    SECMON_PROBE_DENIALS = 5,
    SECMON_PROBE_MS = 1000,
    SECMON_GUESSES = 3,
    SECMON_GUESS_MS = 30000,
    SECMON_PATH = 64
};
struct secmon_event {
    unsigned kind, flags, detail;
    uint32_t uid;
    uint64_t now_ms, pid, value;
    char path[SECMON_PATH];
};
struct secmon_alert {
    unsigned rule;
    uint32_t uid;
    uint64_t pid, detail;
};
struct secmon_state {
    struct {
        uint64_t pid, scan_start, bomb_start, probe_start, last_ms;
        uint16_t ports[SECMON_SCAN_PORTS];
        unsigned port_count, spawns, denials;
        bool scan_fired, bomb_fired, probe_fired;
    } tracked[SECMON_TRACKED];
    uint64_t guess_start;
    unsigned guesses;
    bool guess_fired;
    uint64_t alerts[SECMON_RULES + 1];
};
bool secmon_observe(struct secmon_state *, const struct secmon_event *, struct secmon_alert *);
const char *secmon_rule_name(unsigned rule);
#endif
