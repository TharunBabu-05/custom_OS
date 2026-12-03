#include "ip_route.h"

static unsigned address_bytes(unsigned family)
{ return family==IP_ROUTE_V4 ? 4 : family==IP_ROUTE_V6 ? 16 : 0; }

static bool matches(const uint8_t *a,const uint8_t *b,unsigned prefix)
{
    unsigned full=prefix/8;
    for (unsigned i=0;i<full;++i) { if (a[i]!=b[i]) { return false; } }
    return !(prefix%8) || !((a[full]^b[full])&(0xffu<<(8-prefix%8)));
}

bool ip_route_set(struct ip_route_table *table,const struct ip_route_entry *entry)
{
    if (!table || !entry || !entry->interface) { return false; }
    unsigned bytes=address_bytes(entry->family);
    if (!bytes || entry->prefix>8*bytes) { return false; }
    struct ip_route_entry *free=0;
    for (unsigned i=0;i<IP_ROUTE_LIMIT;++i) {
        struct ip_route_entry *r=&table->entries[i];
        if (!r->family && !free) { free=r; }
        if (r->family==entry->family && r->prefix==entry->prefix && r->interface==entry->interface &&
            matches(r->network,entry->network,r->prefix)) { free=r;break; }
    }
    if (!free) { return false; }
    *free=*entry;
    for (unsigned i=0;i<16;++i) {
        unsigned start=i*8;
        if (entry->prefix<=start) { free->network[i]=0; }
        else if (entry->prefix<start+8) { free->network[i]&=(uint8_t)(0xffu<<(8+start-entry->prefix)); }
        if (i>=bytes) { free->gateway[i]=0; }
    }
    return true;
}

void ip_route_remove_interface(struct ip_route_table *table,unsigned interface)
{
    for (unsigned i=0;i<IP_ROUTE_LIMIT;++i) {
        if (table->entries[i].interface==interface) { table->entries[i]=(struct ip_route_entry){0}; }
    }
}

const struct ip_route_entry *ip_route_lookup(const struct ip_route_table *table,unsigned family,
                                             const uint8_t *address,uint64_t now)
{
    const struct ip_route_entry *best=0;
    if (!table || !address || !address_bytes(family)) { return 0; }
    for (unsigned i=0;i<IP_ROUTE_LIMIT;++i) {
        const struct ip_route_entry *r=&table->entries[i];
        if (r->family!=family || (r->expires && now>=r->expires) || !matches(r->network,address,r->prefix)) { continue; }
        if (!best || r->prefix>best->prefix || (r->prefix==best->prefix &&
            (r->metric<best->metric || (r->metric==best->metric && r->interface<best->interface)))) { best=r; }
    }
    return best;
}
