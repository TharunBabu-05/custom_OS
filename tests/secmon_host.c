/* Host checks for the task 597 rules: each of the twelve attacks raises its
 * alert once, and a day of ordinary activity raises none. */
#include "secmon.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct secmon_state state;
static uint64_t clock_ms = 1000;

static unsigned
feed(unsigned kind, unsigned flags, unsigned detail, uint32_t uid, uint64_t pid, uint64_t value, const char *path)
{
    struct secmon_event e = {kind, flags, detail, uid, clock_ms, pid, value, {0}};
    if (path) { strncpy(e.path, path, sizeof(e.path) - 1); }
    struct secmon_alert a;
    return secmon_observe(&state, &e, &a) ? a.rule : 0;
}

static void benign(void)
{
    /* Root and users at work: shells from the console and SSH, writes in
     * /data and /tmp, root updating /boot, logins, servers on high ports, a
     * build spawning steadily, a debugger on its own child, sandboxed work. */
    for (unsigned round = 0; round < 2000; ++round, clock_ms += 50) {
        uint64_t pid = 10 + round % 40;
        assert(!feed(SECMON_EXEC, SECMON_ROOT, 0, 0, pid, 0, "/boot/SHELL.ELF"));
        assert(!feed(SECMON_EXEC, 0, 0, 1000, pid, 0, "/boot/SHELL.ELF")); /* the SSH server's sessions */
        assert(!feed(SECMON_EXEC, SECMON_SERVICE, 0, 0, pid, 0, "/boot/HTTPGET.ELF"));
        assert(!feed(SECMON_FILE, 0, 0, 1000, pid, SECMON_READ | SECMON_WRITE, "/data/notes.txt"));
        assert(!feed(SECMON_FILE, 0, 0, 1000, pid, SECMON_READ, "/boot/CONFIG.TXT"));
        assert(!feed(SECMON_FILE, SECMON_ROOT, 0, 0, pid, SECMON_WRITE, "/boot/APPS/NEW.ELF"));
        assert(!feed(SECMON_FILE, SECMON_ROOT, 0, 0, pid, SECMON_READ, "/data/.passwd"));
        assert(!feed(SECMON_FILE, 0, 0, 1000, pid, SECMON_READ, "/data/.audits-old"));
        assert(!feed(SECMON_PRIV, SECMON_ROOT, 0, 0, pid, 1000, NULL)); /* root drops privilege */
        assert(!feed(SECMON_PRIV, 0, 0, 1000, pid, 1000, NULL));
        assert(!feed(SECMON_AUTH, 0, 0, 0, pid, 0, NULL));
        if (round % 400 == 0) {
            assert(!feed(SECMON_AUTH, SECMON_REFUSED, 0, 0, pid, 0, NULL));
        } /* a typo every 20 s */
        assert(!feed(SECMON_NET, SECMON_ROOT, SECMON_LISTEN, 0, pid, 22, NULL));
        assert(!feed(SECMON_NET, 0, SECMON_LISTEN, 1000, pid, 8080, NULL));
        assert(!feed(SECMON_NET, 0, SECMON_CONNECT, 1000, pid, 443, NULL));
        assert(!feed(SECMON_NET, 0, SECMON_CONNECT, 1000, pid, 53, NULL));
        assert(!feed(SECMON_SPAWN, 0, 0, 1000, 7, 0, NULL)); /* 20 per second from one make */
        for (unsigned burst = 0; burst < 5; ++burst) { assert(!feed(SECMON_SPAWN, 0, 0, 0, 8, 0, NULL)); }
        if (round % 100 == 0) { assert(!feed(SECMON_SPAWN, SECMON_REFUSED, 0, 1000, 7, 0, NULL)); } /* a full table */
        assert(!feed(SECMON_DEBUG, 0, 0, 1000, pid, pid + 1, NULL));
        if (round % 4 == 0) { assert(!feed(SECMON_DENIAL, 0, 0, 1000, pid, 0, NULL)); }
    }
    for (unsigned r = 1; r <= SECMON_RULES; ++r) { assert(!state.alerts[r]); }
}

static void attacks(void)
{
    clock_ms += 60000;
    assert(feed(SECMON_EXEC, SECMON_SERVICE, 0, 0, 90, 0, "/boot/SHELL.ELF") == SECMON_RULE_NET_SHELL);
    assert(feed(SECMON_EXEC, 0, 0, 1000, 91, 0, "/tmp/x.elf") == SECMON_RULE_TMP_EXEC);
    assert(feed(SECMON_PRIV, SECMON_REFUSED, 0, 1000, 92, 0, NULL) == SECMON_RULE_PRIV_ESCALATION);
    assert(feed(SECMON_FILE, 0, 0, 1000, 93, SECMON_READ, "/data/.passwd") == SECMON_RULE_ACCOUNTS_READ);
    assert(feed(SECMON_FILE, 0, 0, 1000, 94, SECMON_WRITE, "/boot/SHELL.ELF") == SECMON_RULE_BOOT_WRITE);
    assert(feed(SECMON_FILE, SECMON_ROOT, 0, 0, 95, SECMON_CREATE, "/data/.audit") == SECMON_RULE_AUDIT_TAMPER);
    assert(feed(SECMON_DEBUG, SECMON_REFUSED, 0, 1000, 96, 2, NULL) == SECMON_RULE_FOREIGN_DEBUG);
    unsigned scan = 0;
    for (unsigned port = 1; port <= 20; ++port) {
        unsigned r = feed(SECMON_NET, 0, SECMON_CONNECT, 1000, 97, port, NULL);
        if (r) {
            assert(r == SECMON_RULE_PORT_SCAN && port == SECMON_SCAN_PORTS);
            ++scan;
        }
        clock_ms += 10;
    }
    assert(scan == 1);
    unsigned bombs = 0;
    for (unsigned i = 0; i < 60; ++i, clock_ms += 5) {
        unsigned r = feed(SECMON_SPAWN, i % 2 ? SECMON_REFUSED : 0, 0, 1000, 98, 0, NULL);
        bombs += r == SECMON_RULE_FORK_BOMB;
    }
    assert(bombs == 1);
    assert(feed(SECMON_NET, 0, SECMON_LISTEN, 1000, 99, 80, NULL) == SECMON_RULE_LOW_PORT);
    unsigned probes = 0;
    for (unsigned i = 0; i < 24; ++i, clock_ms += 10) {
        probes += feed(SECMON_DENIAL, 0, 0, 1000, 100, 0, NULL) == SECMON_RULE_SANDBOX_PROBE;
    }
    assert(probes == 1);
    clock_ms += SECMON_GUESS_MS + 1;
    unsigned guesses = 0;
    for (unsigned i = 0; i < 6; ++i, clock_ms += 500) {
        guesses += feed(SECMON_AUTH, SECMON_REFUSED, 0, 0, 101, 0, NULL) == SECMON_RULE_LOGIN_GUESS;
    }
    assert(guesses == 1);
    for (unsigned r = 1; r <= SECMON_RULES; ++r) {
        assert(state.alerts[r] == 1);
        assert(strcmp(secmon_rule_name(r), "?") && strcmp(secmon_rule_name(r), "none"));
    }
}

int main(void)
{
    benign();
    attacks();
    puts("PASS: secmon rules: 12 attacks raise one alert each; 2000 rounds of ordinary activity raise none.");
    return 0;
}
