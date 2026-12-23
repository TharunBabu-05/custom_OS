#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include "libc.h"

uint16_t htons(uint16_t n) { return __builtin_bswap16(n); }
uint16_t ntohs(uint16_t n) { return htons(n); }
uint32_t htonl(uint32_t n) { return __builtin_bswap32(n); }
uint32_t ntohl(uint32_t n) { return htonl(n); }

static bool decimal(const char **text, unsigned maximum, unsigned *out)
{
    const char *p = *text;
    if (*p < '0' || *p > '9') { return false; }
    unsigned value = 0;
    do {
        unsigned digit = (unsigned)(*p++ - '0');
        if (digit > maximum || value > (maximum - digit) / 10) { return false; }
        value = value * 10 + digit;
    } while (*p >= '0' && *p <= '9');
    *text = p;
    *out = value;
    return true;
}
static bool parse_v4(const char *p, uint8_t bytes[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned octet;
        if ((*p == '0' && p[1] >= '0' && p[1] <= '9') || !decimal(&p, 255, &octet)) { return false; }
        bytes[i] = (uint8_t)octet;
        if (i == 3) { return !*p; }
        if (*p++ != '.') { return false; }
    }
    return false;
}

static bool parse_v6(const char *p, uint8_t bytes[16])
{
    unsigned used = 0, split = 17;
    if (*p == ':') {
        if (p[1] != ':') { return false; }
        split = 0;
        p += 2;
    }
    while (*p) {
        if (used == 16) { return false; }
        const char *start = p;
        unsigned value = 0, digits = 0;
        for (; *p && *p != ':' && *p != '.'; ++p) {
            unsigned c = (unsigned char)*p;
            if (c >= '0' && c <= '9') {
                c -= '0';
            } else {
                c |= 32;
                if (c < 'a' || c > 'f') { return false; }
                c = c - 'a' + 10;
            }
            if (++digits > 4) { return false; }
            value = (value << 4) | c;
        }
        if (!digits) { return false; }
        if (*p == '.') {
            if (used > 12 || !parse_v4(start, bytes + used)) { return false; }
            used += 4;
            break;
        }
        bytes[used++] = (uint8_t)(value >> 8);
        bytes[used++] = (uint8_t)value;
        if (!*p) { break; }
        ++p;
        if (*p == ':') {
            if (split <= 16) { return false; }
            split = used;
            ++p;
        } else if (!*p) {
            return false;
        }
    }
    if (split > 16) { return used == 16; }
    if (used == 16) { return false; }
    memmove(bytes + split + 16 - used, bytes + split, used - split);
    memset(bytes + split, 0, 16 - used);
    return true;
}

int inet_pton(int family, const char *text, void *out)
{
    uint8_t bytes[16];
    if (family != AF_INET && family != AF_INET6) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (!text || !out) {
        errno = EFAULT;
        return -1;
    }
    bool valid = family == AF_INET ? parse_v4(text, bytes) : parse_v6(text, bytes);
    if (!valid) { return 0; }
    memcpy(out, bytes, family == AF_INET ? 4 : 16);
    return 1;
}

const char *inet_ntop(int family, const void *source, char *out, socklen_t capacity)
{
    char text[INET6_ADDRSTRLEN];
    if (family != AF_INET && family != AF_INET6) {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    if (!source || !out) {
        errno = EFAULT;
        return NULL;
    }
    const uint8_t *bytes = source;
    size_t used = 0;
    if (family == AF_INET) {
        used = (size_t)snprintf(
            text, sizeof(text), "%u.%u.%u.%u", (unsigned)bytes[0], (unsigned)bytes[1], (unsigned)bytes[2],
            (unsigned)bytes[3]);
    } else if (!memcmp(bytes, (const uint8_t[12]){[10] = 255, [11] = 255}, 12)) {
        used = (size_t)snprintf(
            text, sizeof(text), "::ffff:%u.%u.%u.%u", (unsigned)bytes[12], (unsigned)bytes[13], (unsigned)bytes[14],
            (unsigned)bytes[15]);
    } else {
        unsigned words[8];
        unsigned best = 0, length = 0, run = 0;
        for (unsigned i = 0; i < 8; ++i) {
            words[i] = (unsigned)bytes[2 * i] << 8 | bytes[2 * i + 1];
            run = words[i] ? 0 : run + 1;
            if (run > length) {
                best = i + 1 - run;
                length = run;
            }
        }
        for (unsigned i = 0; i < 8;) {
            if (length >= 2 && i == best) {
                text[used++] = ':';
                text[used++] = ':';
                i += length;
                continue;
            }
            if (used && text[used - 1] != ':') { text[used++] = ':'; }
            used += (size_t)snprintf(text + used, sizeof(text) - used, "%x", words[i++]);
        }
        text[used] = 0;
    }
    if (used >= capacity) {
        errno = ENOSPC;
        return NULL;
    }
    memcpy(out, text, used + 1);
    return out;
}

struct address_record {
    struct addrinfo info;
    union {
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
    } address;
};

void freeaddrinfo(struct addrinfo *address)
{
    while (address) {
        struct addrinfo *next = address->ai_next;
        free(address);
        address = next;
    }
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **out)
{
    const struct addrinfo defaults = {0};
    if (!hints) { hints = &defaults; }
    if (!out) { return EAI_NONAME; }
    *out = NULL;
    if (hints->ai_flags & ~(AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV)) { return EAI_BADFLAGS; }
    if (hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET && hints->ai_family != AF_INET6) {
        return EAI_FAMILY;
    }
    if (hints->ai_socktype && hints->ai_socktype != SOCK_STREAM && hints->ai_socktype != SOCK_DGRAM) {
        return EAI_SOCKTYPE;
    }
    if (hints->ai_protocol && hints->ai_protocol != IPPROTO_TCP && hints->ai_protocol != IPPROTO_UDP) {
        return EAI_SERVICE;
    }
    if ((hints->ai_socktype == SOCK_STREAM && hints->ai_protocol == IPPROTO_UDP) ||
        (hints->ai_socktype == SOCK_DGRAM && hints->ai_protocol == IPPROTO_TCP)) {
        return EAI_SERVICE;
    }
    if (!node && !service) { return EAI_NONAME; }
    unsigned port = 0;
    if (service && (!decimal(&service, 65535, &port) || *service)) { return EAI_SERVICE; }
    const int families[] = {AF_INET6, AF_INET};
    struct addrinfo **tail = out;
    for (unsigned i = 0; i < 2; ++i) {
        int family = families[i];
        if (hints->ai_family && hints->ai_family != family) { continue; }
        const char *literal = node;
        if (!literal && family == AF_INET) { literal = hints->ai_flags & AI_PASSIVE ? "0.0.0.0" : "127.0.0.1"; }
        if (!literal) { literal = hints->ai_flags & AI_PASSIVE ? "::" : "::1"; }
        struct in6_addr bytes;
        if (inet_pton(family, literal, &bytes) != 1) { continue; }
        for (int type = SOCK_STREAM; type <= SOCK_DGRAM; ++type) {
            int protocol = type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
            if ((hints->ai_socktype && hints->ai_socktype != type) ||
                (hints->ai_protocol && hints->ai_protocol != protocol)) {
                continue;
            }
            struct address_record *record = malloc(sizeof(*record));
            if (!record) {
                freeaddrinfo(*out);
                *out = NULL;
                return EAI_MEMORY;
            }
            *record = (struct address_record){
                .info = {
                    .ai_flags = hints->ai_flags,
                    .ai_family = family,
                    .ai_socktype = type,
                    .ai_protocol = protocol,
                    .ai_addr = (struct sockaddr *)&record->address}};
            if (family == AF_INET) {
                record->address.v4.sin_family = AF_INET;
                record->address.v4.sin_port = htons((uint16_t)port);
                memcpy(&record->address.v4.sin_addr, &bytes, 4);
                record->info.ai_addrlen = sizeof(record->address.v4);
            } else {
                record->address.v6 = (struct sockaddr_in6){
                    .sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port), .sin6_addr = bytes};
                record->info.ai_addrlen = sizeof(record->address.v6);
            }
            *tail = &record->info;
            tail = &record->info.ai_next;
        }
    }
    return *out ? 0 : EAI_NONAME;
}

const char *gai_strerror(int error)
{
    switch (error) {
        case 0: return "No error";
        case EAI_BADFLAGS: return "Unsupported address lookup flags";
        case EAI_NONAME: return "Numeric address required";
        case EAI_FAMILY: return "Unsupported address family";
        case EAI_SOCKTYPE: return "Unsupported socket type";
        case EAI_SERVICE: return "Invalid numeric service or protocol";
        case EAI_MEMORY: return "Out of memory";
        default: return "Unknown address lookup error";
    }
}
