
#include "mdns.h"
#include "net_wire.h"
#include <string.h>

static const char browse[] = "_ouros._tcp.local";
static const uint8_t multicast4[] = {224, 0, 0, 251}, multicast6[16] = {0xff, 2, [15] = 0xfb};
enum { A = 1, PTR = 12, TXT = 16, AAAA = 28, SRV = 33, ANY = 255, IN = 1, PORT = 5353 };

static size_t text_size(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static void text_copy(char *to, const char *from) { memcpy(to, from, text_size(from) + 1); }
static const char *dot_at(const char *name, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (name[i] == '.') { return name + i; }
    }
    return NULL;
}

static bool canonical(const char *name, char *out, bool service_name)
{
    size_t n = 0, label = 0;
    for (; *name; ++name) {
        unsigned c = (uint8_t)*name;
        if (c == '.' && !name[1]) { break; }
        if (n + 1 >= MDNS_NAME) { return false; }
        if (c == '.') {
            if (!label) { return false; }
            label = 0;
        } else {
            if (c >= 'A' && c <= 'Z') { c += 32; }
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || (service_name && c == '_'))) {
                return false;
            }
            if (++label > 63) { return false; }
        }
        out[n++] = (char)c;
    }
    out[n] = 0;
    return label && n > 6 && same(out + n - 6, ".local");
}

bool mdns_configure(struct mdns *s, const char *host, unsigned port)
{
    char name[MDNS_NAME];
    if (port > 65535 || !canonical(host, name, false)) { return false; }
    size_t label = text_size(name) - 6;
    if (label + sizeof(browse) + 1 > MDNS_NAME || dot_at(name, label)) { return false; }
    text_copy(s->host, name);
    memcpy(s->service, name, label);
    s->service[label] = '.';
    text_copy(s->service + label + 1, browse);
    s->port = port;
    s->conflicts = 0;
    s->size[0] = s->size[1] = 0;
    return true;
}
bool mdns_lookup(struct mdns *s, const char *query, uint64_t now)
{
    char name[MDNS_NAME];
    if (!canonical(query, name, true)) { return false; }
    text_copy(s->query, name);
    s->instance[0] = 0;
    s->answer_name[0] = 0;
    s->answer_port = 0;
    s->expires = 0;
    memset(s->answer4, 0, 4);
    memset(s->answer6, 0, 16);
    s->attempts[0] = s->attempts[1] = 0;
    s->next[0] = s->next[1] = now;
    return true;
}
static bool name_at(const uint8_t *data, size_t size, size_t *at, char name[MDNS_NAME])
{
    size_t p = *at, used = 0;
    bool pointer = false;
    for (unsigned jumps = 0; jumps < 128 && p < size; ++jumps) {
        unsigned n = data[p++];
        if (!n) {
            name[used] = 0;
            if (!pointer) { *at = p; }
            return true;
        }
        if ((n & 0xc0) == 0xc0) {
            if (p >= size) { return false; }
            size_t next = (n & 63) * 256u + data[p++];
            if (next >= p - 2) { return false; }
            if (!pointer) {
                *at = p;
                pointer = true;
            }
            p = next;
            continue;
        }
        if (n > 63 || n > size - p || used + (used != 0) + n >= MDNS_NAME) { return false; }
        if (used) { name[used++] = '.'; }
        while (n--) {
            unsigned c = data[p++];
            if (c < 33 || c > 126 || c == '.') { return false; }
            name[used++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
    }
    return false;
}
static size_t wire_name(uint8_t *out, const char *name)
{
    size_t n = 0;
    while (*name) {
        const char *dot = dot_at(name, text_size(name));
        size_t label = dot ? (size_t)(dot - name) : text_size(name);
        out[n++] = (uint8_t)label;
        memcpy(out + n, name, label);
        n += label;
        name += label + (dot != NULL);
    }
    out[n++] = 0;
    return n;
}
static void
record(uint8_t *data, size_t *at, unsigned *count, const char *owner, unsigned type, const uint8_t *value, size_t n)
{
    if (*at + text_size(owner) + 12 + n > MDNS_PACKET) { return; }
    *at += wire_name(data + *at, owner);
    net_put16(data + *at, type);
    net_put16(data + *at + 2, type == PTR ? IN : IN | 0x8000);
    net_put32(data + *at + 4, type == PTR ? 4500 : 120);
    net_put16(data + *at + 8, (unsigned)n);
    memcpy(data + *at + 10, value, n);
    *at += 10 + n;
    ++*count;
}
static void answer(struct mdns *s, unsigned index, bool service, const uint8_t *v4, const uint8_t *v6)
{
    uint8_t *data = s->response[index], target[MDNS_NAME + 8] = {0};
    memset(data, 0, 12);
    net_put16(data + 2, 0x8400);
    size_t at = 12;
    unsigned count = 0;
    if (service && s->port) {
        size_t n = wire_name(target, s->service);
        record(data, &at, &count, browse, PTR, target, n);
        memset(target, 0, 6);
        net_put16(target + 4, s->port);
        n = wire_name(target + 6, s->host);
        record(data, &at, &count, s->service, SRV, target, n + 6);
        const uint8_t text[] = {0};
        record(data, &at, &count, s->service, TXT, text, sizeof(text));
    }
    if (v4) { record(data, &at, &count, s->host, A, v4, 4); }
    if (v6) { record(data, &at, &count, s->host, AAAA, v6, 16); }
    net_put16(data + 6, count);
    s->size[index] = count ? at : 0;
}
void mdns_receive(struct mdns *s, const struct link_datagram *d, const uint8_t *v4, const uint8_t *v6, uint64_t now)
{
    const uint8_t *p = d->payload;
    if (d->target_port != PORT || d->source_port != PORT || d->hops != 255 || d->bytes < 12 || d->bytes > MDNS_PACKET ||
        !net_equal(d->target, d->family == 4 ? multicast4 : multicast6, d->family == 4 ? 4 : 16) || net_be16(p) != 0 ||
        (net_be16(p + 2) & 0x780f)) {
        return;
    }
    bool response = (p[2] & 128) != 0, wanted = false, service = false;
    unsigned questions = net_be16(p + 4), records = net_be16(p + 6) + net_be16(p + 8) + net_be16(p + 10);
    if (questions > 16 || records > 32) { return; }
    size_t at = 12;
    char owner[MDNS_NAME];
    for (unsigned i = 0; i < questions; ++i) {
        if (!name_at(p, d->bytes, &at, owner) || d->bytes - at < 4) { return; }
        unsigned type = net_be16(p + at), cls = net_be16(p + at + 2) & 0x7fff;
        at += 4;
        if (cls != IN || response) { continue; }
        if (s->host[0] && same(owner, s->host) && (type == A || type == AAAA || type == ANY)) { wanted = true; }
        if (s->port &&
            ((same(owner, browse) && (type == PTR || type == ANY)) ||
             (same(owner, s->service) && (type == SRV || type == TXT || type == ANY)))) {
            wanted = service = true;
        }
    }
    for (unsigned i = 0; i < records; ++i) {
        if (!name_at(p, d->bytes, &at, owner) || d->bytes - at < 10) { return; }
        unsigned type = net_be16(p + at), cls = net_be16(p + at + 2) & 0x7fff, n = net_be16(p + at + 8);
        uint32_t ttl = net_be32(p + at + 4);
        at += 10;
        if (n > d->bytes - at) { return; }
        size_t end = at + n;
        if (response && cls == IN && ttl) {
            uint64_t expires = now + 1000ULL * ttl;
            if (same(owner, s->host) &&
                ((type == A && n == 4 && v4 && !net_equal(v4, p + at, 4)) ||
                 (type == AAAA && n == 16 && v6 && !net_equal(v6, p + at, 16)))) {
                ++s->conflicts;
            }
            if (type == PTR && same(owner, s->query)) {
                size_t position = at;
                char target[MDNS_NAME];
                if (name_at(p, d->bytes, &position, target) && position == end) {
                    text_copy(s->instance, target);
                    s->expires = expires;
                }
            }
            if (type == SRV && n >= 7 && (same(owner, s->instance) || same(owner, s->query))) {
                size_t position = at + 6;
                char target[MDNS_NAME];
                if (name_at(p, d->bytes, &position, target) && position == end) {
                    s->answer_port = net_be16(p + at + 4);
                    text_copy(s->answer_name, target);
                    s->expires = expires;
                }
            }
            if (same(owner, s->query) || same(owner, s->answer_name)) {
                if (type == A && n == 4) {
                    memcpy(s->answer4, p + at, 4);
                    s->expires = expires;
                }
                if (type == AAAA && n == 16) {
                    memcpy(s->answer6, p + at, 16);
                    s->expires = expires;
                }
            }
        }
        at = end;
    }
    if (!response && wanted && !s->conflicts && at == d->bytes) { answer(s, d->family == 4 ? 0 : 1, service, v4, v6); }
}
void mdns_service(
    struct mdns *s, const uint8_t *mac, const uint8_t *v4, const uint8_t *origin6, uint64_t now, ipv6_tx send,
    void *context)
{
    uint8_t query[MDNS_PACKET] = {0};
    size_t size = 0;
    if (s->query[0]) {
        net_put16(query + 4, 1);
        size = 12 + wire_name(query + 12, s->query);
        net_put16(query + size, same(s->query, browse) ? PTR : ANY);
        net_put16(query + size + 2, IN);
        size += 4;
    }
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *source = i ? origin6 : v4;
        if (!source || (!s->size[i] && (!size || s->attempts[i] >= 3 || now < s->next[i]))) { continue; }
        struct link_datagram d = {
            source, i ? multicast6 : multicast4,   s->size[i] ? s->response[i] : query, i ? 6 : 4, PORT, PORT,
            255,    s->size[i] ? s->size[i] : size};
        if (link_udp_send(&d, mac, send, context) == BLOCK_OK) {
            if (s->size[i]) {
                s->size[i] = 0;
            } else {
                ++s->attempts[i];
                s->next[i] = now + 1000ULL * s->attempts[i];
            }
        }
    }
}
