#include "user.h"
#include "libc.h"

static bool unhex(const char *text, unsigned char out[32])
{
    const char digits[] = "0123456789abcdef";
    if (uos_length(text) != 64) { return false; }
    for (unsigned i = 0; i < 64; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'A' && c <= 'F') { c += 'a' - 'A'; }
        unsigned n = 0;
        while (n < 16 && digits[n] != c) { ++n; }
        if (n == 16) { return false; }
        if (i & 1) {
            out[i / 2] |= (unsigned char)n;
        } else {
            out[i / 2] = (unsigned char)(n << 4);
        }
    }
    return true;
}

static void hex(const unsigned char bytes[32])
{
    static const char digits[] = "0123456789abcdef";
    char text[65];
    for (unsigned i = 0; i < 32; ++i) {
        text[2 * i] = digits[bytes[i] >> 4];
        text[2 * i + 1] = digits[bytes[i] & 15];
    }
    text[64] = 0;
    uos_puts(text);
}

static const char *kind(unsigned n)
{
    static const char *const names[] = {"unknown",   "login",  "syscall-filter", "capability", "firewall",
                                        "signature", "lost",   "boot",           "service",    "trust-rotation",
                                        "account",   "unveil", "alert"};
    return n < sizeof(names) / sizeof(*names) ? names[n] : names[0];
}

int app_main(void)
{
    char verb[16] = {0}, anchor[65];
    unsigned argc = (unsigned)uos_argc();
    if (argc > 3 || (argc > 1 && uos_arg(1, verb, sizeof(verb)) <= 0)) { return 2; }
    if (argc > 1 && !strcmp(verb, "verify")) {
        unsigned char expected[32];
        if (argc == 3 && (uos_arg(2, anchor, sizeof(anchor)) != 64 || !unhex(anchor, expected))) { return 2; }
        int64_t result = uos_call2(UOS_SYS_AUDIT, UOS_AUDIT_VERIFY, argc == 3 ? (uintptr_t)expected : 0);
        uos_puts(
            result ? "FAIL: audit chain or checkpoint differs.\n"
                   : "PASS: audit chain and requested checkpoint verified.\n");
        return result != 0;
    }
    if (argc > 2 || (argc == 2 && strcmp(verb, "flush") && strcmp(verb, "dump"))) {
        uos_puts("Usage: auditd [flush | dump | verify [TIP-SHA256]]\n");
        return 2;
    }
    if (!strcmp(verb, "flush") && uos_call2(UOS_SYS_AUDIT, UOS_AUDIT_FLUSH, 0)) {
        uos_puts("Audit flush unavailable.\n");
        return 1;
    }
    struct uos_audit_status s;
    if (uos_call2(UOS_SYS_AUDIT, UOS_AUDIT_STATUS, (uintptr_t)&s)) { return 1; }
    printf(
        "Audit records=%llu pending=%llu lost=%llu state=%u\n", (unsigned long long)s.records,
        (unsigned long long)s.pending, (unsigned long long)s.lost, s.state);
    uos_puts("tip ");
    hex(s.tip);
    uos_puts("\n");
    if (!strcmp(verb, "dump")) {
        for (uint64_t i = 1; i <= s.records; ++i) {
            struct uos_audit_record r;
            if (uos_call4(UOS_SYS_AUDIT, UOS_AUDIT_READ, i, (uintptr_t)&r, 0)) { return 1; }
            printf(
                "%llu %s uid=%u pid=%llu count=%llu argument=%llx ticks=%llu\n", (unsigned long long)r.sequence,
                kind(r.kind), r.uid, (unsigned long long)r.pid, (unsigned long long)r.count,
                (unsigned long long)r.argument, (unsigned long long)r.ticks);
        }
    }
    return s.state >= UOS_AUDIT_INVALID;
}
