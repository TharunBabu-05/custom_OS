/* The WireGuard protocol (task 589); see include/wireguard.h. */
#include "wireguard.h"
#include "blake2s.h"
#include "chacha_aead.h"
#include "x25519.h"

static const char construction[] = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
static const char identifier[] = "WireGuard v1 zx2c4 Jason@zx2c4.com";
static const char label_mac1[] = "mac1----";
static const uint8_t base_point[32] = {9};

static void copy(void *to, const void *from, size_t n)
{
    uint8_t *d = to;
    const uint8_t *s = from;
    for (size_t i = 0; i < n; ++i) { d[i] = s[i]; }
}
static void wipe(void *p, size_t n)
{
    volatile uint8_t *d = p;
    for (size_t i = 0; i < n; ++i) { d[i] = 0; }
}
static bool equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) { diff |= a[i] ^ b[i]; }
    return !diff;
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (uint8_t)(v >> (8 * i)); }
}
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) { p[i] = (uint8_t)(v >> (8 * i)); }
}
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

static void hash2(uint8_t out[32], const void *a, size_t an, const void *b, size_t bn)
{
    struct blake2s s;
    blake2s_init(&s, 32, NULL, 0);
    blake2s_update(&s, a, an);
    blake2s_update(&s, b, bn);
    blake2s_final(&s, out);
}

/* HMAC-BLAKE2s-256 over the concatenation of two inputs. */
static void hmac(uint8_t out[32], const uint8_t key[32], const void *a, size_t an, const void *b, size_t bn)
{
    uint8_t pad[64], inner[32];
    struct blake2s s;
    for (unsigned i = 0; i < 64; ++i) { pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36); }
    blake2s_init(&s, 32, NULL, 0);
    blake2s_update(&s, pad, 64);
    blake2s_update(&s, a, an);
    blake2s_update(&s, b, bn);
    blake2s_final(&s, inner);
    for (unsigned i = 0; i < 64; ++i) { pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x5c); }
    blake2s_init(&s, 32, NULL, 0);
    blake2s_update(&s, pad, 64);
    blake2s_update(&s, inner, 32);
    blake2s_final(&s, out);
    wipe(pad, sizeof(pad));
    wipe(inner, sizeof(inner));
}

/* KDF1..3: the chaining key becomes t1; t2 and t3 go to out2 and out3. */
static void kdf(uint8_t chaining[32], const void *input, size_t bytes, uint8_t *out2, uint8_t *out3)
{
    uint8_t t0[32], t1[32], t2[32];
    const uint8_t one = 1, two = 2, three = 3;
    hmac(t0, chaining, input, bytes, NULL, 0);
    hmac(t1, t0, &one, 1, NULL, 0);
    if (out2 || out3) {
        hmac(t2, t0, t1, 32, &two, 1);
        if (out2) { copy(out2, t2, 32); }
        if (out3) { hmac(out3, t0, t2, 32, &three, 1); }
    }
    copy(chaining, t1, 32);
    wipe(t0, 32);
    wipe(t1, 32);
    wipe(t2, 32);
}

static void mix_hash(uint8_t hash[32], const void *data, size_t bytes) { hash2(hash, hash, 32, data, bytes); }

static void
aead_seal(const uint8_t key[32], uint64_t counter, uint8_t *text, size_t bytes, const uint8_t *aad, size_t aad_bytes)
{
    uint8_t nonce[12] = {0};
    put64(nonce + 4, counter);
    chacha_seal(key, nonce, aad, aad_bytes, text, bytes, text + bytes);
}
static bool
aead_open(const uint8_t key[32], uint64_t counter, uint8_t *text, size_t bytes, const uint8_t *aad, size_t aad_bytes)
{
    uint8_t nonce[12] = {0};
    put64(nonce + 4, counter);
    return chacha_open(key, nonce, aad, aad_bytes, text, bytes, text + bytes);
}

static void mac1(const uint8_t key[32], const uint8_t *message, size_t covered, uint8_t out[16])
{ blake2s(out, 16, key, 32, message, covered); }

void wg_public_key(const uint8_t private_key[32], uint8_t public_key[32])
{
    uint8_t scalar[32];
    copy(scalar, private_key, 32);
    scalar[0] &= 248;
    scalar[31] = (uint8_t)((scalar[31] & 127) | 64);
    (void)x25519(scalar, base_point, public_key);
    wipe(scalar, 32);
}

static bool dh(const uint8_t private_key[32], const uint8_t public_key[32], uint8_t out[32])
{
    uint8_t scalar[32];
    copy(scalar, private_key, 32);
    scalar[0] &= 248;
    scalar[31] = (uint8_t)((scalar[31] & 127) | 64);
    bool ok = x25519(scalar, public_key, out);
    wipe(scalar, 32);
    return ok;
}

bool wg_static_init(
    struct wg_static *s, const uint8_t private_key[32], const uint8_t peer_public[32], const uint8_t psk[32])
{
    copy(s->private_key, private_key, 32);
    wg_public_key(private_key, s->public_key);
    copy(s->peer_public, peer_public, 32);
    if (psk) {
        copy(s->psk, psk, 32);
    } else {
        wipe(s->psk, 32);
    }
    hash2(s->mac1_own, label_mac1, 8, s->public_key, 32);
    hash2(s->mac1_peer, label_mac1, 8, s->peer_public, 32);
    return dh(s->private_key, s->peer_public, s->static_secret);
}

void wg_tai64n(uint64_t unix_seconds, uint32_t nanoseconds, uint8_t out[12])
{
    uint64_t label = 0x400000000000000aULL + unix_seconds; /* TAI64: 2^62 + 10 + seconds */
    for (unsigned i = 0; i < 8; ++i) { out[i] = (uint8_t)(label >> (56 - 8 * i)); }
    for (unsigned i = 0; i < 4; ++i) { out[8 + i] = (uint8_t)(nanoseconds >> (24 - 8 * i)); }
}

/* C = HASH(construction), H = HASH(HASH(C || identifier) || responder static). */
static void start(struct wg_handshake *h, const uint8_t responder_static[32])
{
    blake2s(h->chaining, 32, NULL, 0, construction, sizeof(construction) - 1);
    hash2(h->hash, h->chaining, 32, identifier, sizeof(identifier) - 1);
    mix_hash(h->hash, responder_static, 32);
}

bool wg_initiation_create(
    const struct wg_static *s, struct wg_handshake *h, uint32_t local_index, const uint8_t ephemeral_private[32],
    const uint8_t timestamp[12], uint8_t out[WG_INITIATION_BYTES])
{
    uint8_t key[32], secret[32];
    start(h, s->peer_public);
    h->initiator = true;
    h->local_index = local_index;
    copy(h->ephemeral_private, ephemeral_private, 32);
    wg_public_key(ephemeral_private, h->ephemeral_public);
    wipe(out, WG_INITIATION_BYTES);
    out[0] = WG_INITIATION;
    put32(out + 4, local_index);
    copy(out + 8, h->ephemeral_public, 32);
    kdf(h->chaining, h->ephemeral_public, 32, NULL, NULL);
    mix_hash(h->hash, h->ephemeral_public, 32);
    if (!dh(h->ephemeral_private, s->peer_public, secret)) { return false; }
    kdf(h->chaining, secret, 32, key, NULL);
    copy(out + 40, s->public_key, 32);
    aead_seal(key, 0, out + 40, 32, h->hash, 32);
    mix_hash(h->hash, out + 40, 48);
    kdf(h->chaining, s->static_secret, 32, key, NULL);
    copy(out + 88, timestamp, 12);
    aead_seal(key, 0, out + 88, 12, h->hash, 32);
    mix_hash(h->hash, out + 88, 28);
    mac1(s->mac1_peer, out, 116, out + 116);
    wipe(key, 32);
    wipe(secret, 32);
    return true;
}

bool wg_initiation_consume(const struct wg_static *s, struct wg_handshake *h, const uint8_t in[WG_INITIATION_BYTES])
{
    uint8_t message[WG_INITIATION_BYTES], check[16], key[32], secret[32];
    if (in[0] != WG_INITIATION || in[1] || in[2] || in[3]) { return false; }
    mac1(s->mac1_own, in, 116, check);
    if (!equal(check, in + 116, 16)) { return false; }
    copy(message, in, sizeof(message));
    struct wg_handshake next = {0};
    copy(next.last_timestamp, h->last_timestamp, 12);
    start(&next, s->public_key);
    next.initiator = false;
    next.remote_index = get32(message + 4);
    copy(next.remote_ephemeral, message + 8, 32);
    kdf(next.chaining, next.remote_ephemeral, 32, NULL, NULL);
    mix_hash(next.hash, next.remote_ephemeral, 32);
    bool ok = dh(s->private_key, next.remote_ephemeral, secret);
    if (ok) {
        kdf(next.chaining, secret, 32, key, NULL);
        uint8_t aad[32];
        copy(aad, next.hash, 32);
        mix_hash(next.hash, message + 40, 48);
        ok = aead_open(key, 0, message + 40, 32, aad, 32) && equal(message + 40, s->peer_public, 32);
    }
    if (ok) {
        kdf(next.chaining, s->static_secret, 32, key, NULL);
        uint8_t aad[32];
        copy(aad, next.hash, 32);
        mix_hash(next.hash, message + 88, 28);
        ok = aead_open(key, 0, message + 88, 12, aad, 32);
    }
    if (ok) { /* a replayed or older initiation is refused */
        bool newer = false;
        for (unsigned i = 0; i < 12; ++i) {
            if (message[88 + i] != next.last_timestamp[i]) {
                newer = message[88 + i] > next.last_timestamp[i];
                break;
            }
        }
        ok = newer;
    }
    if (ok) {
        copy(next.last_timestamp, message + 88, 12);
        *h = next;
    }
    wipe(&next, sizeof(next));
    wipe(message, sizeof(message));
    wipe(key, 32);
    wipe(secret, 32);
    return ok;
}

bool wg_response_create(
    const struct wg_static *s, struct wg_handshake *h, uint32_t local_index, const uint8_t ephemeral_private[32],
    uint8_t out[WG_RESPONSE_BYTES])
{
    uint8_t secret[32], tau[32], key[32];
    if (h->initiator) { return false; }
    h->local_index = local_index;
    copy(h->ephemeral_private, ephemeral_private, 32);
    wg_public_key(ephemeral_private, h->ephemeral_public);
    wipe(out, WG_RESPONSE_BYTES);
    out[0] = WG_RESPONSE;
    put32(out + 4, local_index);
    put32(out + 8, h->remote_index);
    copy(out + 12, h->ephemeral_public, 32);
    kdf(h->chaining, h->ephemeral_public, 32, NULL, NULL);
    mix_hash(h->hash, h->ephemeral_public, 32);
    bool ok = dh(h->ephemeral_private, h->remote_ephemeral, secret);
    if (ok) { kdf(h->chaining, secret, 32, NULL, NULL); }
    ok = ok && dh(h->ephemeral_private, s->peer_public, secret);
    if (ok) {
        kdf(h->chaining, secret, 32, NULL, NULL);
        kdf(h->chaining, s->psk, 32, tau, key);
        mix_hash(h->hash, tau, 32);
        aead_seal(key, 0, out + 44, 0, h->hash, 32);
        mix_hash(h->hash, out + 44, 16);
        mac1(s->mac1_peer, out, 60, out + 60);
    }
    wipe(secret, 32);
    wipe(tau, 32);
    wipe(key, 32);
    return ok;
}

bool wg_response_consume(const struct wg_static *s, struct wg_handshake *h, const uint8_t in[WG_RESPONSE_BYTES])
{
    uint8_t message[WG_RESPONSE_BYTES], check[16], secret[32], tau[32], key[32];
    if (!h->initiator || in[0] != WG_RESPONSE || in[1] || in[2] || in[3] || get32(in + 8) != h->local_index) {
        return false;
    }
    mac1(s->mac1_own, in, 60, check);
    if (!equal(check, in + 60, 16)) { return false; }
    copy(message, in, sizeof(message));
    struct wg_handshake next = *h;
    next.remote_index = get32(message + 4);
    copy(next.remote_ephemeral, message + 12, 32);
    kdf(next.chaining, next.remote_ephemeral, 32, NULL, NULL);
    mix_hash(next.hash, next.remote_ephemeral, 32);
    bool ok = dh(next.ephemeral_private, next.remote_ephemeral, secret);
    if (ok) { kdf(next.chaining, secret, 32, NULL, NULL); }
    ok = ok && dh(s->private_key, next.remote_ephemeral, secret);
    if (ok) {
        kdf(next.chaining, secret, 32, NULL, NULL);
        kdf(next.chaining, s->psk, 32, tau, key);
        mix_hash(next.hash, tau, 32);
        uint8_t aad[32];
        copy(aad, next.hash, 32);
        mix_hash(next.hash, message + 44, 16);
        ok = aead_open(key, 0, message + 44, 0, aad, 32);
    }
    if (ok) { *h = next; }
    wipe(&next, sizeof(next));
    wipe(secret, 32);
    wipe(tau, 32);
    wipe(key, 32);
    return ok;
}

void wg_session_derive(struct wg_handshake *h, struct wg_session *session)
{
    uint8_t first[32], second[32];
    copy(first, h->chaining, 32);
    kdf(first, NULL, 0, second, NULL); /* first = t1, second = t2 */
    *session = (struct wg_session){.local_index = h->local_index, .remote_index = h->remote_index, .valid = true};
    copy(session->send_key, h->initiator ? first : second, 32);
    copy(session->recv_key, h->initiator ? second : first, 32);
    uint8_t last[12];
    copy(last, h->last_timestamp, 12);
    wipe(h, sizeof(*h));
    copy(h->last_timestamp, last, 12);
    wipe(first, 32);
    wipe(second, 32);
}

size_t wg_data_seal(struct wg_session *session, const uint8_t *packet, size_t bytes, uint8_t *out)
{
    if (!session->valid || session->send_counter >= (UINT64_MAX >> 4)) { return 0; }
    size_t padded = (bytes + 15) & ~(size_t)15;
    out[0] = WG_DATA;
    out[1] = out[2] = out[3] = 0;
    put32(out + 4, session->remote_index);
    put64(out + 8, session->send_counter);
    copy(out + WG_DATA_HEADER, packet, bytes);
    for (size_t i = bytes; i < padded; ++i) { out[WG_DATA_HEADER + i] = 0; }
    aead_seal(session->send_key, session->send_counter++, out + WG_DATA_HEADER, padded, NULL, 0);
    return WG_DATA_HEADER + padded + WG_TAG;
}

/* RFC 6479 sliding window, as in Linux: recv_highest is the highest
 * counter accepted plus one (0 before any), and the bitmap ring keeps the
 * last WG_WINDOW - 64 counters below it. */
static bool fresh(const struct wg_session *s, uint64_t counter)
{
    uint64_t n = counter + 1;
    if (n > s->recv_highest) { return true; }
    if (s->recv_highest - n > WG_WINDOW - 64) { return false; }
    return !(s->window[(n / 64) % (WG_WINDOW / 64)] >> (n % 64) & 1);
}
static void remember(struct wg_session *s, uint64_t counter)
{
    uint64_t n = counter + 1;
    if (n > s->recv_highest) {
        uint64_t current = s->recv_highest / 64, gap = n / 64 - current;
        for (uint64_t i = 1; i <= gap && i <= WG_WINDOW / 64; ++i) { s->window[(current + i) % (WG_WINDOW / 64)] = 0; }
        s->recv_highest = n;
    }
    s->window[(n / 64) % (WG_WINDOW / 64)] |= 1ULL << (n % 64);
}

bool wg_data_open(struct wg_session *session, uint8_t *message, size_t bytes, uint8_t **packet, size_t *packet_bytes)
{
    if (!session->valid || bytes < WG_DATA_HEADER + WG_TAG || (bytes - WG_DATA_HEADER - WG_TAG) % 16 ||
        message[0] != WG_DATA || message[1] || message[2] || message[3] || get32(message + 4) != session->local_index) {
        return false;
    }
    uint64_t counter = get64(message + 8);
    size_t text = bytes - WG_DATA_HEADER - WG_TAG;
    if (counter >= (UINT64_MAX >> 4) || !fresh(session, counter) ||
        !aead_open(session->recv_key, counter, message + WG_DATA_HEADER, text, NULL, 0)) {
        return false;
    }
    remember(session, counter);
    *packet = message + WG_DATA_HEADER;
    *packet_bytes = text;
    return true;
}
