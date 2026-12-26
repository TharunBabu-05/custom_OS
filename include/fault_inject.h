#ifndef OS_FAULT_INJECT_H
#define OS_FAULT_INJECT_H
/* Seeded fault injection (task 620). `faultinject SITE PERMILLE [SEED]`
 * makes the chosen site fail that often; QEMU builds only
 * (scripts/build.ps1 -FaultInject). The policy is lib/fault_policy.c. */
#include <stdbool.h>
#include <stdint.h>

enum fault_site {
    FAULT_USER_PAGE, /* page_alloc_user: user memory, fork copies, program loading */
    FAULT_BLOCK_READ, /* block_read_window: BLOCK_IO */
    FAULT_BLOCK_WRITE, /* block_write: BLOCK_IO */
    FAULT_NET_RX, /* an inbound frame is dropped */
    FAULT_NET_TX, /* an outbound frame is dropped */
    FAULT_SITES
};

struct fault_policy {
    uint64_t state; /* xorshift64*, never zero */
    uint16_t permille[FAULT_SITES]; /* 0 disarms the site */
    uint64_t calls[FAULT_SITES], injected[FAULT_SITES];
};
void fault_policy_seed(struct fault_policy *, uint64_t seed);
bool fault_policy_hit(struct fault_policy *, enum fault_site);
const char *fault_site_name(enum fault_site);
bool fault_site_parse(const char *, enum fault_site *);

#ifdef OUROS_FAULT_INJECT
extern unsigned fault_inject_armed; /* bit per armed site */
bool fault_inject_hit(enum fault_site);
static inline bool fault_inject(enum fault_site site)
{
    return __builtin_expect((__atomic_load_n(&fault_inject_armed, __ATOMIC_RELAXED) >> site) & 1u, 0) &&
        fault_inject_hit(site);
}
#else
static inline bool fault_inject(enum fault_site site)
{
    (void)site;
    return false;
}
#endif
bool fault_inject_command(const char *line);
#endif
