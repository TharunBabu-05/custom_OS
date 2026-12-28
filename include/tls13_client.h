#ifndef OS_TLS13_CLIENT_H
#define OS_TLS13_CLIENT_H
#include "tls13_auth.h"
#include "tls13_keys.h"

enum { TLS13_ECHO_MAX = 256 };
struct tls13_io {
    void *context;
    bool (*read_exact)(void *, void *, size_t);
    bool (*write_all)(void *, const void *, size_t);
    bool (*random)(void *, void *, size_t);
};
enum { TLS13_CHANNEL_RECORD = TLS13_TRANSCRIPT_MAX + 256 };
enum { TLS13_TICKET_MAX = 512, TLS13_TICKET_MESSAGE_MAX = 1024 };
struct tls13_session {
    unsigned char ticket[TLS13_TICKET_MAX], psk[TLS13_HASH_MAX], trust_id[32];
    char host[254];
    uint64_t issued, expires, valid_until;
    uint32_t age_add;
    unsigned suite, port, ticket_bytes;
    bool http11;
};
struct tls13_traffic {
    unsigned char key[32], iv[12];
    unsigned key_bytes;
    uint64_t sequence;
    bool chacha;
};
struct tls13_channel {
    struct tls13_io io;
    struct tls13_traffic rx, tx;
    size_t start, end, ticket_remaining;
    unsigned char ticket_header[4];
    unsigned ticket_header_bytes, suite, group, signature_scheme;
    bool active, peer_closed, http11;
    unsigned char *receive_buffer;
    struct tls13_session *session;
    uint64_t session_now;
    unsigned char resumption_master[TLS13_HASH_MAX], ticket_message[TLS13_TICKET_MESSAGE_MAX];
    size_t ticket_used;
    bool resumed;
    unsigned char pending[TLS13_CHANNEL_RECORD];
    /* A server that required client certificates: the client leaf SHA-256. */
    unsigned char peer_certificate[32];
    bool peer_authenticated;
};
struct tls13_identity {
    const struct tls13_certificate *chain;
    size_t count;
    bool (*sign)(void *, const unsigned char digest[32], unsigned char der[72], size_t *);
    void *context;
    /* Servers: require a client certificate chaining to these (task 590),
     * checked by verify_client, normally tls13_authenticate_client. Being a
     * pointer, it links path validation only into servers that use it. */
    const struct tls13_roots *clients;
    enum tls13_auth_result (*verify_client)(
        const void *transcript, size_t certificate, size_t length, unsigned suite, const struct tls13_roots *,
        unsigned char peer[32], size_t *finished);
};
enum tls13_client_result {
    TLS13_CLIENT_OK,
    TLS13_CLIENT_ARGUMENT,
    TLS13_CLIENT_RANDOM,
    TLS13_CLIENT_IO,
    TLS13_CLIENT_RECORD,
    TLS13_CLIENT_HELLO,
    TLS13_CLIENT_AUTH,
    TLS13_CLIENT_ECHO,
    TLS13_CLIENT_RESPONSE
};

enum { TLS13_LARGE_RECORD_BYTES = 5u + 16384u + 256u };

/* Called only after the server is authenticated. A final empty span marks
 * authenticated close_notify. Return false to reject or stop the response. */
typedef bool (*tls13_response_fn)(void *, const unsigned char *, size_t);
enum tls13_client_result tls13_request(
    const struct tls13_io *, const char *name, tls13_trust_fn trust, void *trust_context, const void *request,
    size_t bytes, tls13_response_fn response, void *response_context, enum tls13_auth_result *auth);
enum tls13_client_result tls13_request_large(
    const struct tls13_io *, const char *name, tls13_trust_fn trust, void *trust_context, const void *request,
    size_t bytes, tls13_response_fn response, void *response_context, void *record_buffer, size_t record_buffer_bytes,
    unsigned max_records, enum tls13_auth_result *auth);

/* One bounded TLS 1.3 connection and echo exchange over a connected stream.
 * The entropy callback must supply fresh cryptographic random bytes. */
enum tls13_client_result tls13_echo(
    const struct tls13_io *, const char *name, tls13_trust_fn trust, void *trust_context, const void *message,
    size_t bytes, enum tls13_auth_result *auth);
enum tls13_client_result tls13_connect(
    struct tls13_channel *, const struct tls13_io *, const char *, tls13_trust_fn, void *, const struct tls13_roots *,
    enum tls13_auth_result *);
enum tls13_client_result tls13_connect_http(
    struct tls13_channel *, const struct tls13_io *, const char *, tls13_trust_fn, void *, const struct tls13_roots *,
    enum tls13_auth_result *);
enum tls13_client_result tls13_connect_h2(
    struct tls13_channel *, const struct tls13_io *, const char *, const struct tls13_roots *,
    enum tls13_auth_result *);
/* Session must start zeroed and remain valid until the channel closes.
 * Only CA-authenticated HTTPS with explicit UTC can use this cache. */
enum tls13_client_result tls13_connect_http_cached(
    struct tls13_channel *, const struct tls13_io *, const char *, unsigned port, const struct tls13_roots *,
    struct tls13_session *, enum tls13_auth_result *);
enum tls13_client_result tls13_accept(struct tls13_channel *, const struct tls13_io *, const struct tls13_identity *);
enum tls13_client_result
tls13_accept_http(struct tls13_channel *, const struct tls13_io *, const struct tls13_identity *);
int64_t tls13_read(struct tls13_channel *, void *, size_t);
bool tls13_write(struct tls13_channel *, const void *, size_t);
bool tls13_close(struct tls13_channel *);
/* Optional storage of TLS13_LARGE_RECORD_BYTES bytes, owned by the caller
 * until channel close. Set only on a fresh active channel. */
void tls13_receive_buffer(struct tls13_channel *, unsigned char *);
#endif
