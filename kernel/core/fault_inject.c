/* Fault injection (task 620): one seeded policy for every site, taken
 * under a spin lock with interrupts masked, since user page allocations
 * also run on worker CPUs. */
#include "fault_inject.h"
#include "arch.h"
#include "console.h"
#include "irq.h"

#ifdef OUROS_FAULT_INJECT
unsigned fault_inject_armed;
static struct fault_policy policy = {.state = 0x9e3779b97f4a7c15ULL};
static unsigned lock;
static uint64_t seed_used = 0x9e3779b97f4a7c15ULL;

static uint64_t take(void)
{
    uint64_t flags = irq_save();
    while (__atomic_exchange_n(&lock, 1u, __ATOMIC_ACQUIRE)) { arch_cpu_relax(); }
    return flags;
}
static void give(uint64_t flags)
{
    __atomic_store_n(&lock, 0u, __ATOMIC_RELEASE);
    irq_restore(flags);
}

bool fault_inject_hit(enum fault_site site)
{
    uint64_t flags = take();
    bool hit = fault_policy_hit(&policy, site);
    give(flags);
    return hit;
}

static bool number(const char **p, uint64_t limit, uint64_t *out)
{
    uint64_t v = 0;
    const char *s = *p;
    if (*s < '0' || *s > '9') { return false; }
    while (*s >= '0' && *s <= '9') {
        if (v > (limit - (uint64_t)(*s - '0')) / 10) { return false; }
        v = v * 10 + (uint64_t)(*s++ - '0');
    }
    *p = s;
    *out = v;
    return true;
}
static bool word(const char **line, const char *w, char out[16])
{
    const char *p = *line;
    unsigned n = 0;
    if (w) {
        while (*w && *p == *w) {
            ++p;
            ++w;
        }
        if (*w || (*p && *p != ' ')) { return false; }
    } else {
        while (*p && *p != ' ' && n < 15) { out[n++] = *p++; }
        if (!n || (*p && *p != ' ')) { return false; }
        out[n] = 0;
    }
    while (*p == ' ') { ++p; }
    *line = p;
    return true;
}

static void status(void)
{
    uint64_t flags = take();
    struct fault_policy copy = policy;
    uint64_t seed = seed_used;
    give(flags);
    uint64_t total = 0;
    for (unsigned i = 0; i < FAULT_SITES; ++i) {
        console_write("FAULT site=");
        console_write(fault_site_name((enum fault_site)i));
        console_write(" permille=");
        console_u64(copy.permille[i]);
        console_write(" calls=");
        console_u64(copy.calls[i]);
        console_write(" injected=");
        console_u64(copy.injected[i]);
        console_write("\n");
        total += copy.injected[i];
    }
    console_write("FAULT total injected=");
    console_u64(total);
    console_write(" seed=");
    console_u64(seed);
    console_write("\n");
}

bool fault_inject_command(const char *line)
{
    char name[16];
    if (!word(&line, "faultinject", name)) { return false; }
    if (!*line) {
        status();
        return true;
    }
    if (word(&line, "off", name) && !*line) {
        __atomic_store_n(&fault_inject_armed, 0u, __ATOMIC_RELEASE);
        uint64_t flags = take();
        for (unsigned i = 0; i < FAULT_SITES; ++i) { policy.permille[i] = 0; }
        give(flags);
        console_write("Fault injection off.\n");
        return true;
    }
    if (word(&line, "reset", name) && !*line) {
        uint64_t flags = take();
        for (unsigned i = 0; i < FAULT_SITES; ++i) { policy.calls[i] = policy.injected[i] = 0; }
        give(flags);
        console_write("Fault counters reset.\n");
        return true;
    }
    enum fault_site site;
    uint64_t permille, seed = 0;
    if (!word(&line, NULL, name) || !fault_site_parse(name, &site) || !number(&line, 1000, &permille) ||
        (*line && (*line++ != ' ' || !number(&line, UINT64_MAX, &seed) || *line))) {
        console_write("Usage: faultinject [off | reset | userpage|blockread|blockwrite|netrx|nettx PERMILLE [SEED]]\n");
        return true;
    }
    uint64_t flags = take();
    policy.permille[site] = (uint16_t)permille;
    if (seed) {
        fault_policy_seed(&policy, seed);
        seed_used = seed;
    }
    unsigned armed = 0;
    for (unsigned i = 0; i < FAULT_SITES; ++i) { armed |= policy.permille[i] ? 1u << i : 0; }
    give(flags);
    __atomic_store_n(&fault_inject_armed, armed, __ATOMIC_RELEASE);
    console_write("Fault injection ");
    console_write(fault_site_name(site));
    console_write(" permille=");
    console_u64(permille);
    console_write(".\n");
    return true;
}
#else
bool fault_inject_command(const char *line)
{
    const char *w = "faultinject";
    while (*w && *line == *w) {
        ++line;
        ++w;
    }
    if (*w || (*line && *line != ' ')) { return false; }
    console_write("Fault injection is not built into this kernel (QEMU builds only).\n");
    return true;
}
#endif
