#ifndef OUROS_WIREGUARD_H
#define OUROS_WIREGUARD_H
/* The WireGuard protocol (task 589): Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s
 * handshake messages, transport data and a replay window, as in the
 * WireGuard whitepaper (https://www.wireguard.com/papers/wireguard.pdf).
 * No I/O, clocks or randomness: callers supply ephemeral keys, indices
 * and TAI64N timestamps. Cookie replies (under load) are not produced. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    WG_INITIATION = 1,
    WG_RESPONSE = 2,
    WG_DATA = 4,
    WG_INITIATION_BYTES = 148,
    WG_RESPONSE_BYTES = 92,
    WG_DATA_HEADER = 16,
    WG_TAG = 16,
    WG_WINDOW = 2048
};
struct wg_static {
    uint8_t private_key[32], public_key[32], peer_public[32], psk[32];
    uint8_t mac1_own[32], mac1_peer[32], static_secret[32];
};
struct wg_handshake {
    uint8_t chaining[32], hash[32], ephemeral_private[32], ephemeral_public[32], remote_ephemeral[32];
    uint8_t last_timestamp[12];
    uint32_t local_index, remote_index;
    bool initiator;
};
struct wg_session {
    uint8_t send_key[32], recv_key[32];
    uint32_t local_index, remote_index;
    uint64_t send_counter, recv_highest;
    uint64_t window[WG_WINDOW / 64];
    bool valid;
};

/* Set up from our private key, the peer's public key and an optional
 * preshared key; false if the keys share no secret. */
bool wg_static_init(
    struct wg_static *, const uint8_t private_key[32], const uint8_t peer_public[32], const uint8_t psk[32]);
void wg_public_key(const uint8_t private_key[32], uint8_t public_key[32]);
void wg_tai64n(uint64_t unix_seconds, uint32_t nanoseconds, uint8_t out[12]);
bool wg_initiation_create(
    const struct wg_static *, struct wg_handshake *, uint32_t local_index, const uint8_t ephemeral_private[32],
    const uint8_t timestamp[12], uint8_t out[WG_INITIATION_BYTES]);
/* Checks mac1, that the sender is the configured peer, and that the
 * timestamp is newer than the last one this handshake state accepted. */
bool wg_initiation_consume(const struct wg_static *, struct wg_handshake *, const uint8_t in[WG_INITIATION_BYTES]);
bool wg_response_create(
    const struct wg_static *, struct wg_handshake *, uint32_t local_index, const uint8_t ephemeral_private[32],
    uint8_t out[WG_RESPONSE_BYTES]);
bool wg_response_consume(const struct wg_static *, struct wg_handshake *, const uint8_t in[WG_RESPONSE_BYTES]);
/* Derive transport keys and clear the handshake's secrets. */
void wg_session_derive(struct wg_handshake *, struct wg_session *);
/* A transport message for packet; returns its size (header, packet padded
 * to 16 bytes, tag), or 0 when the session cannot send. out must hold
 * WG_DATA_HEADER + bytes + 15 + WG_TAG bytes. */
size_t wg_data_seal(struct wg_session *, const uint8_t *packet, size_t bytes, uint8_t *out);
/* Authenticate and decrypt a transport message in place, refusing replays.
 * *packet points into message; *packet_bytes includes any padding. */
bool wg_data_open(struct wg_session *, uint8_t *message, size_t bytes, uint8_t **packet, size_t *packet_bytes);
#endif
