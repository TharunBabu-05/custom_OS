/* Host tests for the seeded fault injection policy (task 620). */
#include "host_assert.h"
#include "fault_inject.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct fault_policy a = {0}, b = {0};
    fault_policy_seed(&a, 42);
    fault_policy_seed(&b, 42);
    /* Disarmed sites count calls and never fail. */
    for (unsigned i = 0; i < 1000; ++i) { assert(!fault_policy_hit(&a, FAULT_BLOCK_READ)); }
    assert(a.calls[FAULT_BLOCK_READ] == 1000 && !a.injected[FAULT_BLOCK_READ] && a.state == b.state);
    /* The same seed replays the same failures. */
    a.permille[FAULT_USER_PAGE] = b.permille[FAULT_USER_PAGE] = 100;
    for (unsigned i = 0; i < 100000; ++i) {
        assert(fault_policy_hit(&a, FAULT_USER_PAGE) == fault_policy_hit(&b, FAULT_USER_PAGE));
    }
    /* 100 per mille fails close to a tenth of the calls. */
    assert(a.injected[FAULT_USER_PAGE] > 9500 && a.injected[FAULT_USER_PAGE] < 10500);
    /* A different seed gives a different sequence; 1000 per mille always fails. */
    struct fault_policy c = {0};
    fault_policy_seed(&c, 43);
    c.permille[FAULT_USER_PAGE] = 100;
    unsigned differ = 0;
    fault_policy_seed(&a, 42);
    for (unsigned i = 0; i < 1000; ++i) {
        differ += fault_policy_hit(&a, FAULT_USER_PAGE) != fault_policy_hit(&c, FAULT_USER_PAGE);
    }
    assert(differ > 50);
    c.permille[FAULT_NET_RX] = 1000;
    for (unsigned i = 0; i < 100; ++i) { assert(fault_policy_hit(&c, FAULT_NET_RX)); }
    /* A zero seed still gives a working stream; bad sites are refused. */
    fault_policy_seed(&c, 0);
    assert(c.state && !fault_policy_hit(&c, FAULT_SITES));
    enum fault_site site;
    for (unsigned i = 0; i < FAULT_SITES; ++i) {
        assert(fault_site_parse(fault_site_name((enum fault_site)i), &site) && site == (enum fault_site)i);
    }
    assert(!fault_site_parse("userpages", &site) && !fault_site_parse("", &site) && !fault_site_parse("net", &site));
    assert(!strcmp(fault_site_name(FAULT_BLOCK_WRITE), "blockwrite"));
    printf(
        "PASS: fault policy replays a seed, fails %llu of 100000 calls at 100 per mille, and parses its %u sites.\n",
        (unsigned long long)b.injected[FAULT_USER_PAGE], (unsigned)FAULT_SITES);
    return 0;
}
