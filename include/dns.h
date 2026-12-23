#ifndef OS_DNS_H
#define OS_DNS_H
#include "block.h"
#define DNS_NAME_MAX 253
#define DNS_MESSAGE_MAX 512
#define DNS_TCP_MESSAGE_MAX 4096
#define DNS_QUERY_MAX 271
enum { DNS_A = 1, DNS_AAAA = 28 };
enum dns_status {
    DNS_IDLE,
    DNS_PENDING,
    DNS_SUCCESS,
    DNS_NXDOMAIN,
    DNS_NODATA,
    DNS_SERVER_ERROR,
    DNS_TRUNCATED,
    DNS_UNSUPPORTED,
    DNS_TIMEOUT,
    DNS_CANCELLED,
    DNS_STREAM_LENGTH
};
/* One outstanding IN query, with no recursion, allocation or I/O.
 * A response is only committed by the owner after a successful packet write. */
struct dns_query {
    enum dns_status status, observed_status;
    bool attempted, issued, written, seen;
    char name[DNS_NAME_MAX + 1];
    unsigned id, port;
    unsigned char address[16];
    uint32_t ttl;
    unsigned cnames, rcode, type;
    unsigned sent, received, ignored, malformed;
};
enum { DNS_CACHE_LIMIT = 4 };
struct dns_cache_entry {
    uint64_t stored, lifetime;
    uint64_t scope;
    char name[DNS_NAME_MAX + 1];
    unsigned char address[16];
    enum dns_status status;
    unsigned type;
};
struct dns_cache {
    struct dns_cache_entry entries[DNS_CACHE_LIMIT];
};
struct dns_cache_scope {
    uint64_t lease_origin, generation;
    uint32_t server;
    uint16_t port;
};
/* Each interface owns its cache and scope. A lease or resolver transition
 * invalidates old answers, even when the interface later returns to it. */
uint64_t dns_cache_scope_update(
    struct dns_cache_scope *, struct dns_cache *, uint64_t lease_origin, uint32_t server, uint16_t port);
bool dns_cache_get(const struct dns_cache *, uint64_t scope, const char *, uint64_t now, struct dns_query *);
bool dns_cache_get_type(
    const struct dns_cache *, uint64_t scope, const char *, unsigned type, uint64_t now, struct dns_query *);
void dns_cache_put(struct dns_cache *, uint64_t scope, const struct dns_query *, uint64_t now);
bool dns_name_normalize(const char *, char out[DNS_NAME_MAX + 1]);
enum block_result dns_begin(struct dns_query *, const char *, const unsigned char entropy[32]);
enum block_result dns_begin_type(struct dns_query *, const char *, const unsigned char entropy[32], unsigned);
enum block_result dns_encode(const struct dns_query *, void *, size_t, size_t *);
void dns_receive(struct dns_query *, const void *, size_t);
void dns_receive_tcp(struct dns_query *, const void *, size_t);
const char *dns_status_text(enum dns_status);
bool dns_selftest(void);
#endif
