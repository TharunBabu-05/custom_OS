#include "user.h"

/* Sandbox permissions and syscall filters, identical on AArch64, x86-64 and
 * RV64 (shared rules in kernel/syscall/policy.c). Needs a writable /data and
 * loopback TCP. Each failing step prints its number and the observed value. */
static int fail(int step, int64_t value)
{
    char line[64] = "FAIL: policy step ";
    size_t at = 18;
    if (step >= 10) { line[at++] = (char)('0' + step / 10); }
    line[at++] = (char)('0' + step % 10);
    const char *middle = " value=";
    while (*middle) { line[at++] = *middle++; }
    if (value < 0) {
        line[at++] = '-';
        value = -value;
    }
    char digits[20];
    unsigned n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value && n < sizeof(digits));
    while (n) { line[at++] = digits[--n]; }
    line[at++] = '\n';
    line[at] = 0;
    uos_puts(line);
    return step;
}
#define EXPECT(step, value, condition) \
    do { \
        int64_t got_ = (value); \
        if (!(condition)) { return fail(step, got_); } \
    } while (0)

int app_main(void)
{
    const unsigned restricted = UOS_POLICY_ALL & ~(unsigned)(UOS_ALLOW_FILE_WRITE | UOS_ALLOW_NETWORK);
    EXPECT(1, uos_policy_get(0), got_ == UOS_POLICY_ALL);
    /* Handles opened before the restriction must be revoked by it. */
    EXPECT(2, uos_replace("/data/policy-a", "a", 1), got_ == 1);
    int64_t writer = uos_nfd_open("/data/policy-a", UOS_READ | UOS_WRITE);
    EXPECT(3, writer, got_ >= 3);
    /* Without a network the revocation half of the socket check is skipped;
     * the permission check after restricting (step 17) still applies. */
    int64_t listener = uos_nfd_tcp_listen(7151);
    bool network = listener >= 3;
    if (!network) { uos_puts("policy: no network; socket revocation not exercised.\n"); }

    /* Filters: errno rules apply, and a rule cannot be changed later. */
    struct uos_syscall_filter filter = {{0}};
    filter.rule[UOS_SYS_TIME_US] = 5;
    EXPECT(5, uos_filter_restrict(&filter), got_ == 0);
    EXPECT(6, uos_call2(UOS_SYS_TIME_US, 0, 0), got_ == -5);
    filter.rule[UOS_SYS_TIME_US] = 6;
    EXPECT(7, uos_filter_restrict(&filter), got_ == UOS_EACCES);

    /* Permissions only shrink. */
    EXPECT(8, uos_policy_restrict(restricted), got_ == 0);
    EXPECT(9, uos_policy_get(0), got_ == restricted);
    EXPECT(10, uos_policy_restrict(UOS_POLICY_ALL), got_ == UOS_EACCES);
    EXPECT(11, uos_policy_restrict(UOS_POLICY_ALL + 1), got_ == UOS_ERROR);

    /* No new writes; reads still work; the earlier writer is gone. */
    EXPECT(12, uos_replace("/data/policy-b", "b", 1), got_ == UOS_EACCES);
    EXPECT(13, uos_nfd_open("/data/policy-a", UOS_WRITE), got_ == UOS_EACCES);
    int64_t reader = uos_nfd_open("/data/policy-a", UOS_READ);
    EXPECT(14, reader, got_ >= 3);
    EXPECT(15, uos_nfd_close((unsigned)reader), got_ == 0);
    EXPECT(16, uos_nfd_write((unsigned)writer, "x", 1), got_ < 0);

    /* No new sockets; the earlier listener is gone. */
    EXPECT(17, uos_nfd_tcp_listen(7152), got_ == UOS_EACCES);
    if (network) { EXPECT(18, uos_nfd_close((unsigned)listener), got_ < 0); }

    /* A child inherits both the permissions and the filter. */
    int64_t child = uos_fork();
    if (!child) {
        bool inherited = uos_policy_get(0) == restricted && uos_replace("/data/policy-c", "c", 1) == UOS_EACCES &&
            uos_call2(UOS_SYS_TIME_US, 0, 0) == -5;
        return inherited ? 42 : 1;
    }
    EXPECT(19, child, got_ > 0);
    EXPECT(20, uos_wait((uint64_t)child), got_ == 42);

    /* A kill rule stops the caller with 128+SIGSYS. */
    child = uos_fork();
    if (!child) {
        struct uos_syscall_filter kill = {{0}};
        kill.rule[UOS_SYS_GETPID] = UOS_FILTER_KILL;
        if (uos_filter_restrict(&kill)) { return 2; }
        (void)uos_getpid();
        return 3;
    }
    EXPECT(21, child, got_ > 0);
    EXPECT(22, uos_wait((uint64_t)child), got_ == 128 + UOS_SIGSYS);

    uos_puts("PASS: sandbox permissions, filters, handle revocation and inheritance.\n");
    return 0;
}
