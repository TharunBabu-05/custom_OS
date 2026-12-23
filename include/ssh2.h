#ifndef OUROS_SSH2_H
#define OUROS_SSH2_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sha256.h"

enum { SSH_PACKET_LIMIT = 16384, SSH_APPLICATION_MAX = 4096 };
struct ssh_io {
    void *context;
    bool (*read)(void *, void *, size_t);
    bool (*write)(void *, const void *, size_t);
    bool (*random)(void *, void *, size_t);
};
struct ssh_cipher {
    bool active;
    uint8_t key[16], nonce[12];
};
struct ssh_fields {
    const uint8_t *p;
    size_t n;
    bool bad;
};
struct ssh_message {
    uint8_t *p;
    size_t n, cap;
    bool bad;
};
struct ssh_signer {
    void *context;
    const uint8_t *public_key;
    size_t (*sign)(void *, const uint8_t digest[32], uint8_t der[72]);
};
struct ssh_peer {
    struct ssh_io io;
    struct ssh_cipher tx, rx;
    struct sha256 versions;
    struct ssh_signer signer;
    const uint8_t *identity;
    uint8_t session[32], wire[SSH_PACKET_LIMIT + 20];
    uint8_t queued[SSH_PACKET_LIMIT * 2];
    size_t queued_read, queued_end;
    uint64_t tx_bytes, rx_bytes;
    uint64_t rekey_after;
    uint64_t rekey_ms, last_exchange_ms;
    uint64_t (*clock_ms)(void *);
    unsigned exchanges;
    bool server, failed;
};

uint8_t ssh_byte(struct ssh_fields *);
uint32_t ssh_uint(struct ssh_fields *);
struct ssh_fields ssh_string(struct ssh_fields *);
bool ssh_equal(struct ssh_fields, const char *);
bool ssh_end(const struct ssh_fields *);
void ssh_push_byte(struct ssh_message *, uint8_t);
void ssh_push_uint(struct ssh_message *, uint32_t);
void ssh_push_string(struct ssh_message *, const void *, size_t);
void ssh_push_text(struct ssh_message *, const char *);

bool ssh_send(struct ssh_peer *, const struct ssh_message *);
bool ssh_receive(struct ssh_peer *, struct ssh_fields *);
/* Read one packet. A handled transport message returns CONTROL so a relay
 * can service other endpoints before waiting for channel data. */
enum ssh_receive_result { SSH_RECEIVE_ERROR, SSH_RECEIVE_CONTROL, SSH_RECEIVE_MESSAGE };
enum ssh_receive_result ssh_receive_step(struct ssh_peer *, struct ssh_fields *);
bool ssh_pending(const struct ssh_peer *);
bool ssh_handshake(struct ssh_peer *, bool server, const uint8_t identity[]);
bool ssh_handshake_signer(struct ssh_peer *, const struct ssh_signer *);
bool ssh_authenticate(struct ssh_peer *, bool server, const char *username, const uint8_t credential[]);
bool ssh_authenticate_signer(struct ssh_peer *, const char *username, const struct ssh_signer *);
/* A null host validates a complete plain known_hosts file. Otherwise require
 * an exact host and port entry and return its P-256 public key. */
bool ssh_known_hosts(const void *data, size_t bytes, const char *host, unsigned port, uint8_t key[64]);
#endif
