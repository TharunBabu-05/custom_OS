/* The seeded decision behind fault injection (task 620): one xorshift64*
 * stream, so a seed replays the same sequence of failures for the same
 * sequence of calls. */
#include "fault_inject.h"

static const char *const names[FAULT_SITES] = {"userpage", "blockread", "blockwrite", "netrx", "nettx"};

const char *fault_site_name(enum fault_site site) { return (unsigned)site < FAULT_SITES ? names[site] : "?"; }

bool fault_site_parse(const char *text, enum fault_site *out)
{
    for (unsigned i = 0; i < FAULT_SITES; ++i) {
        const char *a = text, *b = names[i];
        while (*b && *a == *b) {
            ++a;
            ++b;
        }
        if (!*b && !*a) {
            *out = (enum fault_site)i;
            return true;
        }
    }
    return false;
}

void fault_policy_seed(struct fault_policy *p, uint64_t seed) { p->state = seed ? seed : 0x9e3779b97f4a7c15ULL; }

bool fault_policy_hit(struct fault_policy *p, enum fault_site site)
{
    if ((unsigned)site >= FAULT_SITES) { return false; }
    ++p->calls[site];
    if (!p->permille[site]) { return false; }
    uint64_t x = p->state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    p->state = x;
    bool hit = (x * 0x2545f4914f6cdd1dULL) % 1000 < p->permille[site];
    if (hit) { ++p->injected[site]; }
    return hit;
}
