#include "ip_route.h"

static unsigned address_bytes(unsigned family) { return family == IP_ROUTE_V4 ? 4 : family == IP_ROUTE_V6 ? 16 : 0; }

static bool matches(const uint8_t *a, const uint8_t *b, unsigned prefix)
{
    unsigned full = prefix / 8;
    for (unsigned i = 0; i < full; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return !(prefix % 8) || !((a[full] ^ b[full]) & (0xffu << (8 - prefix % 8)));
}

bool ip_route_set(struct ip_route_table *table, const struct ip_route_entry *entry)
{
    if (!table || !entry || !entry->interface) { return false; }
    unsigned bytes = address_bytes(entry->family);
    if (!bytes || entry->prefix > 8 * bytes) { return false; }
    unsigned next;
    if (!rcu_write_slot(&table->rcu, &next)) { return false; }
    unsigned current = rcu_current(&table->rcu);
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) { table->entries[next][i] = table->entries[current][i]; }
    struct ip_route_entry *free = 0;
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) {
        struct ip_route_entry *r = &table->entries[next][i];
        if (!r->family && !free) { free = r; }
        if (r->family == entry->family && r->prefix == entry->prefix && r->interface == entry->interface &&
            matches(r->network, entry->network, r->prefix) &&
            (entry->family != IP_ROUTE_V6 || entry->prefix || matches(r->gateway, entry->gateway, 128))) {
            free = r;
            break;
        }
    }
    if (!free) { return false; }
    *free = *entry;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned start = i * 8;
        if (entry->prefix <= start) {
            free->network[i] = 0;
        } else if (entry->prefix < start + 8) {
            free->network[i] &= (uint8_t)(0xffu << (8 + start - entry->prefix));
        }
        if (i >= bytes) { free->gateway[i] = 0; }
    }
    rcu_publish(&table->rcu);
    return true;
}

bool ip_route_remove_interface(struct ip_route_table *table, unsigned interface)
{
    unsigned next;
    if (!table || !rcu_write_slot(&table->rcu, &next)) { return false; }
    unsigned current = rcu_current(&table->rcu);
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) {
        struct ip_route_entry entry = table->entries[current][i];
        table->entries[next][i] = entry.interface == interface ? (struct ip_route_entry){0} : entry;
    }
    rcu_publish(&table->rcu);
    return true;
}

bool ip_route_expire(struct ip_route_table *table, uint64_t now)
{
    unsigned current = rcu_current(&table->rcu), next;
    bool expired = false;
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) {
        const struct ip_route_entry *r = &table->entries[current][i];
        expired |= r->family && r->expires && now >= r->expires;
    }
    if (!expired) { return true; }
    if (!rcu_write_slot(&table->rcu, &next)) { return false; }
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) {
        struct ip_route_entry r = table->entries[current][i];
        table->entries[next][i] = r.expires && now >= r.expires ? (struct ip_route_entry){0} : r;
    }
    rcu_publish(&table->rcu);
    return true;
}

bool ip_route_lookup(
    struct ip_route_table *table, unsigned family, const uint8_t *address, uint64_t now, unsigned cpu,
    struct ip_route_entry *result)
{
    const struct ip_route_entry *best = 0;
    if (!table || !result || !address || cpu >= RCU_CPUS || !address_bytes(family)) { return false; }
    unsigned slot = rcu_read_lock(&table->rcu, cpu);
    for (unsigned i = 0; i < IP_ROUTE_LIMIT; ++i) {
        const struct ip_route_entry *r = &table->entries[slot][i];
        if (r->family != family || (r->expires && now >= r->expires) || !matches(r->network, address, r->prefix)) {
            continue;
        }
        if (!best || r->prefix > best->prefix ||
            (r->prefix == best->prefix &&
             (r->metric < best->metric || (r->metric == best->metric && r->interface < best->interface)))) {
            best = r;
        }
    }
    if (best) { *result = *best; }
    rcu_read_unlock(&table->rcu, cpu);
    return best != 0;
}
