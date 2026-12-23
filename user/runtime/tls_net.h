#ifndef OS_USER_TLS_NET_H
#define OS_USER_TLS_NET_H
#include "user.h"
#include "tls13_client.h"

struct tls_net {
    uint64_t socket;
    int64_t deadline, error;
};
struct tls_net_server {
    unsigned char der[TLS13_TRANSCRIPT_MAX], key[32];
    uint64_t key_handle;
    struct tls13_certificate chain[TLS13_CERT_CHAIN_MAX];
    struct tls13_identity identity;
};
bool tls_net_identity_load(struct tls_net_server *, const char *certificate, const char *key);
bool tls_net_identity_bundle(struct tls_net_server *, const char *file);
bool tls_net_peer(const char *address, const char *port, struct uos_tcp_peer *);
bool tls_net_open(struct tls_net *, const struct uos_tcp_peer *);
bool tls_net_connect(struct tls_net *, const char *address, const char *host, unsigned port, int64_t deadline);
struct tls13_io tls_net_io(struct tls_net *);
void tls_net_close(struct tls_net *);
bool tls_net_check_pin(const struct pinned_cert *, void *);
int tls_net_failure(enum tls13_client_result, enum tls13_auth_result, int64_t policy, int64_t network);
bool tls_file(const char *path, void *, size_t, size_t *);
#endif
