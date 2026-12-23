#include "ssh2.h"
#include "aes_gcm.h"
#include "crypto.h"
#include "ecdsa.h"
#include "net_wire.h"
#include "p256.h"
#include "sha256.h"
#include <string.h>

static const char ident[] = "SSH-2.0-OurOS";
static const char kex_name[] = "ecdh-sha2-nistp256", key_name[] = "ecdsa-sha2-nistp256";
static const char cipher_name[] = "aes128-gcm@openssh.com", mac_name[] = "hmac-sha2-256";

uint8_t ssh_byte(struct ssh_fields *r)
{
    if (r->bad || !r->n) {
        r->bad = true;
        return 0;
    }
    --r->n;
    return *r->p++;
}
uint32_t ssh_uint(struct ssh_fields *r)
{
    if (r->bad || r->n < 4) {
        r->bad = true;
        return 0;
    }
    uint32_t value = net_be32(r->p);
    r->p += 4;
    r->n -= 4;
    return value;
}
struct ssh_fields ssh_string(struct ssh_fields *r)
{
    uint32_t bytes = ssh_uint(r);
    if (r->bad || bytes > r->n) {
        r->bad = true;
        return (struct ssh_fields){.bad = true};
    }
    struct ssh_fields field = {r->p, bytes, false};
    r->p += bytes;
    r->n -= bytes;
    return field;
}
bool ssh_equal(struct ssh_fields r, const char *s) { return !r.bad && r.n == strlen(s) && !memcmp(r.p, s, r.n); }
bool ssh_end(const struct ssh_fields *r) { return !r->bad && !r->n; }

static void push(struct ssh_message *w, const void *p, size_t n)
{
    if (w->bad || n > w->cap - w->n) {
        w->bad = true;
        return;
    }
    if (n) {
        memcpy(w->p + w->n, p, n);
        w->n += n;
    }
}
void ssh_push_byte(struct ssh_message *w, uint8_t v) { push(w, &v, 1); }
void ssh_push_uint(struct ssh_message *w, uint32_t v)
{
    uint8_t b[4];
    net_put32(b, v);
    push(w, b, sizeof(b));
}
void ssh_push_string(struct ssh_message *w, const void *p, size_t n)
{
    if (n > UINT32_MAX) {
        w->bad = true;
        return;
    }
    ssh_push_uint(w, (uint32_t)n);
    push(w, p, n);
}
void ssh_push_text(struct ssh_message *w, const char *s) { ssh_push_string(w, s, strlen(s)); }

static void increment_nonce(uint8_t nonce[12])
{
    for (unsigned i = 12; i > 4; --i) {
        if (++nonce[i - 1]) { break; }
    }
}
static bool send_packet(struct ssh_peer *p, const struct ssh_message *message)
{
    if (p->failed || message->bad || !message->n || message->n > SSH_PACKET_LIMIT - 32 || p->tx_bytes >= (1ULL << 30)) {
        return false;
    }
    bool secure = p->tx.active;
    unsigned align = secure ? 16 : 8;
    size_t body = message->n + 1, pad = align - (body + (secure ? 0 : 4)) % align;
    if (pad < 4) { pad += align; }
    body += pad;
    net_put32(p->wire, (uint32_t)body);
    p->wire[4] = (uint8_t)pad;
    memcpy(p->wire + 5, message->p, message->n);
    if (!p->io.random(p->io.context, p->wire + 5 + message->n, pad)) { return false; }
    if (secure) {
        if (!aes128_gcm_seal(p->tx.key, p->tx.nonce, p->wire, 4, p->wire + 4, body, p->wire + 4 + body)) {
            return false;
        }
        increment_nonce(p->tx.nonce);
    }
    p->tx_bytes += body;
    return p->io.write(p->io.context, p->wire, 4 + body + (secure ? 16 : 0));
}
static bool receive_packet(struct ssh_peer *p, struct ssh_fields *message)
{
    bool secure = p->rx.active;
    for (unsigned i = 0; i < 16; ++i) {
        if (p->failed || p->rx_bytes >= (1ULL << 30) || !p->io.read(p->io.context, p->wire, 4)) { return false; }
        uint32_t size = net_be32(p->wire);
        if (size < 6 || size > SSH_PACKET_LIMIT || (secure ? size % 16 : (size + 4) % 8) ||
            !p->io.read(p->io.context, p->wire + 4, size + (secure ? 16 : 0))) {
            return false;
        }
        if (secure) {
            if (!aes128_gcm_open(p->rx.key, p->rx.nonce, p->wire, 4, p->wire + 4, size, p->wire + 4 + size)) {
                return false;
            }
            increment_nonce(p->rx.nonce);
        }
        unsigned padding = p->wire[4], type = p->wire[5];
        p->rx_bytes += size;
        if (padding < 4 || padding >= size - 1 || type == 1) { return false; }
        if (type == 2 || type == 4) { continue; }
        *message = (struct ssh_fields){p->wire + 5, size - 1 - padding, false};
        return true;
    }
    return false;
}

static void mpint(struct ssh_message *w, const uint8_t bytes[32])
{
    unsigned start = 0;
    while (start < 32 && !bytes[start]) { ++start; }
    bool pad = start < 32 && (bytes[start] & 128);
    ssh_push_uint(w, 32 - start + pad);
    if (pad) { ssh_push_byte(w, 0); }
    push(w, bytes + start, 32 - start);
}
static bool read_mpint(struct ssh_fields *r, uint8_t out[32])
{
    struct ssh_fields data = ssh_string(r);
    if (data.bad || !data.n || (data.p[0] & 128)) { return false; }
    if (!data.p[0]) {
        if (data.n < 2 || !(data.p[1] & 128)) { return false; }
        --data.n;
        ++data.p;
    }
    if (data.n > 32) { return false; }
    memset(out, 0, 32 - data.n);
    memcpy(out + 32 - data.n, data.p, data.n);
    return true;
}
static bool random_scalar(struct ssh_peer *p, uint8_t scalar[32])
{
    for (unsigned i = 0; i < 4; ++i) {
        if (!p->io.random(p->io.context, scalar, 32)) { return false; }
        if (p256_scalar_valid(scalar)) { return true; }
    }
    return false;
}
static bool public_key(const uint8_t scalar[32], uint8_t sec1[65])
{
    uint8_t generator[64];
    p256_generator(generator);
    sec1[0] = 4;
    return p256_multiply(scalar, generator, sec1 + 1);
}
static void key_blob(struct ssh_message *w, const uint8_t sec1[65])
{
    ssh_push_text(w, key_name);
    ssh_push_text(w, "nistp256");
    ssh_push_string(w, sec1, 65);
}
static struct ssh_fields key_point(struct ssh_fields key)
{
    if (!ssh_equal(ssh_string(&key), key_name) || !ssh_equal(ssh_string(&key), "nistp256")) {
        return (struct ssh_fields){.bad = true};
    }
    struct ssh_fields point = ssh_string(&key);
    if (!ssh_end(&key) || point.bad || point.n != 65 || point.p[0] != 4) { return (struct ssh_fields){.bad = true}; }
    return point;
}
static void hash(const void *data, size_t bytes, uint8_t result[32])
{
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, data, bytes);
    sha256_final(&h, result);
}
static void hash_string(struct sha256 *h, struct ssh_fields field)
{
    uint8_t len[4];
    net_put32(len, (uint32_t)field.n);
    sha256_update(h, len, sizeof(len));
    sha256_update(h, field.p, field.n);
}
static bool signature(
    struct ssh_peer *peer, struct ssh_message *out, const uint8_t scalar[32], const uint8_t digest[32],
    const struct ssh_signer *signer)
{
    uint8_t der[72], r[32], s[32], encoded[74], blob[108];
    size_t n;
    if (signer) {
        n = signer->sign(signer->context, digest, der);
    } else {
        uint8_t nonce[32];
        n = random_scalar(peer, nonce) ? ecdsa_p256_sign(scalar, nonce, digest, der) : 0;
        crypto_wipe(nonce, sizeof(nonce));
    }
    if (n > sizeof(der)) { return false; }
    if (!n || !ecdsa_p256_decode_der(der, n, r, s)) { return false; }
    struct ssh_message integers = {.p = encoded, .cap = sizeof(encoded)}, sig = {.p = blob, .cap = sizeof(blob)};
    mpint(&integers, r);
    mpint(&integers, s);
    ssh_push_text(&sig, key_name);
    ssh_push_string(&sig, integers.p, integers.n);
    ssh_push_string(out, sig.p, sig.n);
    return !integers.bad && !sig.bad && !out->bad;
}
static bool verify(struct ssh_fields sig, const uint8_t key[64], const uint8_t digest[32])
{
    if (!ssh_equal(ssh_string(&sig), key_name)) { return false; }
    struct ssh_fields integers = ssh_string(&sig);
    uint8_t r[32], s[32];
    return ssh_end(&sig) && read_mpint(&integers, r) && read_mpint(&integers, s) && ssh_end(&integers) &&
        ecdsa_p256_verify(key, digest, r, s);
}
static bool lists(struct ssh_fields r)
{
    if (ssh_byte(&r) != 20 || r.n < 16) { return false; }
    r.p += 16;
    r.n -= 16;
    const char *want[] = {kex_name, key_name, cipher_name, cipher_name, mac_name, mac_name, "none", "none"};
    for (unsigned i = 0; i < 8; ++i) {
        struct ssh_fields field = ssh_string(&r);
        if (field.bad) { return false; }
        bool found = false;
        while (field.n) {
            size_t count = 0;
            while (count < field.n && field.p[count] != ',') { ++count; }
            if (ssh_equal((struct ssh_fields){field.p, count, false}, want[i])) {
                found = true;
                break;
            }
            field.p += count;
            field.n -= count;
            if (field.n) {
                ++field.p;
                --field.n;
            }
        }
        if (!found && i != 4 && i != 5) { return false; } /* GCM authenticates the packet. */
    }
    (void)ssh_string(&r);
    (void)ssh_string(&r);
    return !ssh_byte(&r) && !ssh_uint(&r) && ssh_end(&r);
}
static bool exchange_ident(struct ssh_peer *p, uint8_t *line, size_t *n)
{
    if (!p->io.write(p->io.context, ident, sizeof(ident) - 1) || !p->io.write(p->io.context, "\r\n", 2)) {
        return false;
    }
    for (*n = 0; *n < 254; ++*n) {
        if (!p->io.read(p->io.context, line + *n, 1)) { return false; }
        if (line[*n] == '\n') {
            if (*n && line[*n - 1] == '\r') { --*n; }
            return *n > 8 && !memcmp(line, "SSH-2.0-", 8);
        }
        if (!line[*n]) { return false; }
    }
    return false;
}
static void derive(
    const struct ssh_message *secret, const uint8_t exchange[32], const uint8_t session[32], uint8_t label,
    uint8_t *out, size_t size)
{
    struct sha256 h;
    uint8_t key[32];
    sha256_init(&h);
    sha256_update(&h, secret->p, secret->n);
    sha256_update(&h, exchange, 32);
    sha256_update(&h, &label, 1);
    sha256_update(&h, session, 32);
    sha256_final(&h, key);
    memcpy(out, key, size);
    crypto_wipe(key, sizeof(key));
}
static bool setup_keys(struct ssh_peer *p, bool server, const struct ssh_message *secret, const uint8_t exchange[32])
{
    uint8_t command = 21;
    struct ssh_message send = {&command, 1, 1, false};
    struct ssh_fields recv;
    if (!send_packet(p, &send)) { return false; }
    derive(secret, exchange, p->session, server ? 'B' : 'A', p->tx.nonce, 12);
    derive(secret, exchange, p->session, server ? 'D' : 'C', p->tx.key, 16);
    p->tx.active = true;
    p->tx_bytes = 0;
    if (!receive_packet(p, &recv) || ssh_byte(&recv) != 21 || !ssh_end(&recv)) { return false; }
    derive(secret, exchange, p->session, server ? 'A' : 'B', p->rx.nonce, 12);
    derive(secret, exchange, p->session, server ? 'C' : 'D', p->rx.key, 16);
    p->rx.active = true;
    p->rx_bytes = 0;
    ++p->exchanges;
    return true;
}
static void exchange_hash(
    bool server, const struct sha256 *prefix, struct ssh_fields key, struct ssh_fields remote, const uint8_t local[65],
    const struct ssh_message *secret, uint8_t exchange[32])
{
    struct sha256 h = *prefix;
    struct ssh_fields pub = {local, 65, false};
    hash_string(&h, key);
    hash_string(&h, server ? remote : pub);
    hash_string(&h, server ? pub : remote);
    sha256_update(&h, secret->p, secret->n);
    sha256_final(&h, exchange);
}
static bool key_exchange(
    struct ssh_peer *p, bool server, const uint8_t identity[], const struct sha256 *prefix, const uint8_t scalar[32],
    const uint8_t public[65], struct ssh_message *secret, const struct ssh_signer *signer, uint8_t exchange[32])
{
    uint8_t packet[384], shared[64], digest[32], keybuf[128], host[65];
    struct ssh_message out = {.p = packet, .cap = sizeof(packet)};
    struct ssh_fields message, key, point, sig = {0};
    if (!server) {
        ssh_push_byte(&out, 30);
        ssh_push_string(&out, public, 65);
        if (!send_packet(p, &out)) { return false; }
        out.n = 0;
    }
    if (!receive_packet(p, &message) || ssh_byte(&message) != (server ? 30 : 31)) { return false; }
    struct ssh_message blob = {.p = keybuf, .cap = sizeof(keybuf)};
    if (server) {
        if (signer) {
            host[0] = 4;
            memcpy(host + 1, signer->public_key, 64);
        } else if (!public_key(identity, host)) {
            return false;
        }
        key_blob(&blob, host);
        key = (struct ssh_fields){blob.p, blob.n, blob.bad};
    } else {
        key = ssh_string(&message);
        struct ssh_fields known = key_point(key);
        if (known.bad || !crypto_equal(known.p + 1, identity, 64)) { return false; }
    }
    point = ssh_string(&message);
    if (!server) { sig = ssh_string(&message); }
    if (!ssh_end(&message) || point.bad || point.n != 65 || point.p[0] != 4 ||
        !p256_multiply(scalar, point.p + 1, shared)) {
        return false;
    }
    mpint(secret, shared);
    crypto_wipe(shared, sizeof(shared));
    if (secret->bad) { return false; }
    exchange_hash(server, prefix, key, point, public, secret, exchange);
    hash(exchange, 32, digest);
    if (server) {
        ssh_push_byte(&out, 31);
        ssh_push_string(&out, key.p, key.n);
        ssh_push_string(&out, public, 65);
        return signature(p, &out, identity, digest, signer) && send_packet(p, &out);
    }
    return verify(sig, identity, digest);
}
static void compact_queue(struct ssh_peer *p)
{
    if (!p->queued_read) { return; }
    size_t remain = p->queued_end - p->queued_read;
    if (remain) { memmove(p->queued, p->queued + p->queued_read, remain); }
    p->queued_read = 0;
    p->queued_end = remain;
}
static bool rekey_due(const struct ssh_peer *p)
{
    if (!p->exchanges || p->failed) { return false; }
    uint64_t limit = p->rekey_after ? p->rekey_after : (1ULL << 29);
    uint64_t now = p->clock_ms ? p->clock_ms(p->io.context) : 0;
    bool elapsed = p->clock_ms && p->rekey_ms && now >= p->last_exchange_ms && now - p->last_exchange_ms >= p->rekey_ms;
    return p->tx_bytes >= limit || p->rx_bytes >= limit || elapsed;
}
static bool negotiate(struct ssh_peer *p, const struct ssh_fields *initiator)
{
    uint8_t buffer[384], cookie[16], scalar[32], public[65], shared[37], exchange[32];
    if (!p->io.random(p->io.context, cookie, sizeof(cookie))) { return false; }
    struct ssh_message out = {.p = buffer, .cap = sizeof(buffer)};
    ssh_push_byte(&out, 20);
    push(&out, cookie, sizeof(cookie));
    const char *names[] = {kex_name, key_name, cipher_name, cipher_name, mac_name, mac_name, "none", "none", "", ""};
    for (unsigned i = 0; i < 10; ++i) { ssh_push_text(&out, names[i]); }
    ssh_push_byte(&out, 0);
    ssh_push_uint(&out, 0);
    struct ssh_fields remote, here = {buffer, out.n, false};
    struct sha256 prefix = p->versions;
    if (!p->server) { hash_string(&prefix, here); }
    if (initiator) {
        remote = *initiator;
        if (!lists(remote)) { return false; }
        hash_string(&prefix, remote);
        if (!send_packet(p, &out)) { return false; }
    } else {
        if (!send_packet(p, &out)) { return false; }
        for (;;) {
            if (!receive_packet(p, &remote)) { return false; }
            if (remote.p[0] == 20) { break; }
            compact_queue(p);
            if (!p->exchanges || remote.n + 4 > sizeof(p->queued) - p->queued_end) { return false; }
            net_put32(p->queued + p->queued_end, (uint32_t)remote.n);
            memcpy(p->queued + p->queued_end + 4, remote.p, remote.n);
            p->queued_end += 4 + remote.n;
        }
        if (!lists(remote)) { return false; }
        hash_string(&prefix, remote);
    }
    if (p->server) { hash_string(&prefix, here); }
    struct ssh_message secret = {.p = shared, .cap = sizeof(shared)};
    const struct ssh_signer *signer = p->signer.sign ? &p->signer : NULL;
    bool ok = random_scalar(p, scalar) && public_key(scalar, public) &&
        key_exchange(p, p->server, p->identity, &prefix, scalar, public, &secret, signer, exchange);
    crypto_wipe(scalar, sizeof(scalar));
    if (ok) {
        if (!p->exchanges) { memcpy(p->session, exchange, sizeof(p->session)); }
        ok = setup_keys(p, p->server, &secret, exchange);
        if (ok && p->clock_ms) { p->last_exchange_ms = p->clock_ms(p->io.context); }
    }
    crypto_wipe(shared, sizeof(shared));
    return ok;
}

static bool fail_transport(struct ssh_peer *p)
{
    p->failed = true;
    crypto_wipe(&p->tx, sizeof(p->tx));
    crypto_wipe(&p->rx, sizeof(p->rx));
    return false;
}

static bool handshake(struct ssh_peer *p, bool server, const uint8_t identity[], const struct ssh_signer *signer)
{
    uint8_t line[255];
    size_t n;
    if (!exchange_ident(p, line, &n)) { return fail_transport(p); }
    struct ssh_fields ours = {(const uint8_t *)ident, sizeof(ident) - 1, false}, theirs = {line, n, false};
    sha256_init(&p->versions);
    hash_string(&p->versions, server ? theirs : ours);
    hash_string(&p->versions, server ? ours : theirs);
    p->server = server;
    p->identity = identity;
    if (signer) { p->signer = *signer; }
    return negotiate(p, NULL) || fail_transport(p);
}

bool ssh_send(struct ssh_peer *p, const struct ssh_message *message)
{
    if (rekey_due(p) && !negotiate(p, NULL)) { return fail_transport(p); }
    return send_packet(p, message);
}

bool ssh_pending(const struct ssh_peer *p) { return p->queued_read < p->queued_end; }

enum ssh_receive_result ssh_receive_step(struct ssh_peer *p, struct ssh_fields *message)
{
    if (p->failed) { return SSH_RECEIVE_ERROR; }
    bool received = true;
    if (ssh_pending(p)) {
        size_t bytes = net_be32(p->queued + p->queued_read);
        memcpy(p->wire, p->queued + p->queued_read + 4, bytes);
        p->queued_read += bytes + 4;
        if (!ssh_pending(p)) { p->queued_read = p->queued_end = 0; }
        *message = (struct ssh_fields){p->wire, bytes, false};
    } else {
        if (rekey_due(p) && !negotiate(p, NULL)) {
            (void)fail_transport(p);
            return SSH_RECEIVE_ERROR;
        }
        received = receive_packet(p, message);
    }
    if (received) {
        unsigned type = message->p[0];
        if (type == 20 && p->exchanges) {
            if (negotiate(p, message)) { return SSH_RECEIVE_CONTROL; }
        } else if (type == 80 && p->exchanges) {
            struct ssh_fields request = *message;
            (void)ssh_byte(&request);
            struct ssh_fields name = ssh_string(&request);
            uint8_t reply = ssh_byte(&request);
            uint8_t denied = 82;
            struct ssh_message failure = {&denied, 1, 1, false};
            if (name.n && !request.bad && reply <= 1 && (!reply || ssh_send(p, &failure))) {
                return SSH_RECEIVE_CONTROL;
            }
        } else {
            return SSH_RECEIVE_MESSAGE;
        }
    }
    (void)fail_transport(p);
    return SSH_RECEIVE_ERROR;
}

bool ssh_receive(struct ssh_peer *p, struct ssh_fields *message)
{
    for (unsigned tries = 0; tries < 8; ++tries) {
        enum ssh_receive_result result = ssh_receive_step(p, message);
        if (result != SSH_RECEIVE_CONTROL) { return result == SSH_RECEIVE_MESSAGE; }
    }
    return fail_transport(p);
}

bool ssh_handshake(struct ssh_peer *p, bool server, const uint8_t identity[])
{ return handshake(p, server, identity, NULL); }
bool ssh_handshake_signer(struct ssh_peer *p, const struct ssh_signer *signer)
{ return signer && signer->public_key && signer->sign && handshake(p, true, NULL, signer); }

static void auth_digest(const struct ssh_peer *p, const uint8_t *request, size_t bytes, uint8_t out[32])
{
    struct sha256 h;
    sha256_init(&h);
    hash_string(&h, (struct ssh_fields){p->session, sizeof(p->session), false});
    sha256_update(&h, request, bytes);
    sha256_final(&h, out);
}
static bool server_auth(struct ssh_peer *p, const char *username, const uint8_t *credential)
{
    uint8_t bytes[192];
    for (unsigned i = 0; i < 8; ++i) {
        struct ssh_fields r;
        if (!ssh_receive(p, &r)) { return false; }
        const uint8_t *data = r.p;
        if (ssh_byte(&r) != 50) { return false; }
        bool user = ssh_equal(ssh_string(&r), username);
        bool service = ssh_equal(ssh_string(&r), "ssh-connection");
        bool method = ssh_equal(ssh_string(&r), "publickey");
        struct ssh_message out = {.p = bytes, .cap = sizeof(bytes)};
        if (user && service && method) {
            uint8_t signed_request = ssh_byte(&r);
            bool algorithm = ssh_equal(ssh_string(&r), key_name);
            struct ssh_fields blob = ssh_string(&r), point = key_point(blob);
            if (algorithm && !point.bad && crypto_equal(point.p + 1, credential, 64)) {
                if (!signed_request && ssh_end(&r)) {
                    ssh_push_byte(&out, 60);
                    ssh_push_text(&out, key_name);
                    ssh_push_string(&out, blob.p, blob.n);
                    if (!ssh_send(p, &out)) { return false; }
                    continue;
                }
                if (signed_request == 1) {
                    uint8_t digest[32];
                    auth_digest(p, data, (size_t)(r.p - data), digest);
                    struct ssh_fields sig = ssh_string(&r);
                    if (ssh_end(&r) && verify(sig, credential, digest)) {
                        ssh_push_byte(&out, 52);
                        return ssh_send(p, &out);
                    }
                }
            }
        }
        ssh_push_byte(&out, 51);
        ssh_push_text(&out, "publickey");
        ssh_push_byte(&out, 0);
        if (!ssh_send(p, &out)) { return false; }
    }
    return false;
}
static bool authenticate(
    struct ssh_peer *p, bool server, const char *username, const uint8_t credential[], const struct ssh_signer *signer)
{
    uint8_t bytes[512];
    struct ssh_message out = {.p = bytes, .cap = sizeof(bytes)};
    struct ssh_fields r;
    if (server &&
        (!ssh_receive(p, &r) || ssh_byte(&r) != 5 || !ssh_equal(ssh_string(&r), "ssh-userauth") || !ssh_end(&r))) {
        return false;
    }
    ssh_push_byte(&out, server ? 6 : 5);
    ssh_push_text(&out, "ssh-userauth");
    if (!ssh_send(p, &out)) { return false; }
    if (server) { return server_auth(p, username, credential); }
    if (!ssh_receive(p, &r) || ssh_byte(&r) != 6 || !ssh_equal(ssh_string(&r), "ssh-userauth") || !ssh_end(&r)) {
        return false;
    }
    uint8_t point[65], key[128], digest[32];
    if (signer) {
        point[0] = 4;
        memcpy(point + 1, signer->public_key, 64);
    } else if (!public_key(credential, point)) {
        return false;
    }
    struct ssh_message blob = {.p = key, .cap = sizeof(key)};
    key_blob(&blob, point);
    out.n = 0;
    ssh_push_byte(&out, 50);
    ssh_push_text(&out, username);
    ssh_push_text(&out, "ssh-connection");
    ssh_push_text(&out, "publickey");
    ssh_push_byte(&out, 1);
    ssh_push_text(&out, key_name);
    ssh_push_string(&out, blob.p, blob.n);
    auth_digest(p, out.p, out.n, digest);
    if (blob.bad || out.bad || !signature(p, &out, credential, digest, signer) || !ssh_send(p, &out)) { return false; }
    for (unsigned i = 0; i < 8; ++i) {
        if (!ssh_receive(p, &r)) { return false; }
        uint8_t type = ssh_byte(&r);
        if (type != 53) { return type == 52 && ssh_end(&r); }
    }
    return false;
}

bool ssh_authenticate(struct ssh_peer *p, bool server, const char *username, const uint8_t credential[])
{ return authenticate(p, server, username, credential, NULL); }
bool ssh_authenticate_signer(struct ssh_peer *p, const char *username, const struct ssh_signer *signer)
{ return signer && signer->public_key && signer->sign && authenticate(p, false, username, NULL, signer); }

static struct ssh_fields host_word(const uint8_t **at, const uint8_t *end)
{
    while (*at < end && (**at == ' ' || **at == '\t')) { ++*at; }
    const uint8_t *start = *at;
    while (*at < end && **at != ' ' && **at != '\t') { ++*at; }
    return (struct ssh_fields){start, (size_t)(*at - start), false};
}

static bool decode_host_key(struct ssh_fields text, uint8_t key[64])
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    /* The supported SSH ECDSA blob is exactly 104 bytes, with one '='. */
    uint8_t decoded[104];
    if (text.n != 140 || text.p[139] != '=') { return false; }
    unsigned accumulator = 0, bits = 0, used = 0;
    for (size_t i = 0; i < text.n - 1; ++i) {
        const char *digit = memchr(alphabet, text.p[i], 64);
        if (!digit) { return false; }
        accumulator = (accumulator << 6) | (unsigned)(digit - alphabet);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            decoded[used++] = (uint8_t)(accumulator >> bits);
        }
    }
    if (used != sizeof(decoded) || (accumulator & ((1u << bits) - 1))) { return false; }
    struct ssh_fields point = key_point((struct ssh_fields){decoded, used, false});
    if (point.bad || !p256_point_valid(point.p + 1)) { return false; }
    memcpy(key, point.p + 1, 64);
    return true;
}

static bool host_field(struct ssh_fields field)
{
    size_t start = 0, end = field.n;
    if (!end || end > 262) { return false; }
    if (field.p[0] == '[') {
        while (start < end && field.p[start] != ']') { ++start; }
        if (start < 2 || end - start < 3 || field.p[start + 1] != ':') { return false; }
        unsigned port = 0;
        for (size_t i = start + 2; i < end; ++i) {
            unsigned digit = (unsigned)field.p[i] - '0';
            if (digit > 9 || port > (65535 - digit) / 10) { return false; }
            port = port * 10 + digit;
        }
        if (!port || (end - start > 3 && field.p[start + 2] == '0')) { return false; }
        end = start;
        start = 1;
    }
    for (size_t i = start; i < end; ++i) {
        unsigned c = field.p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool ssh_known_hosts(const void *data, size_t bytes, const char *host, unsigned port, uint8_t key[64])
{
    char target[263];
    if (!data || !bytes || bytes > 4096 || (host && (!key || !port || port > 65535 || strlen(host) > 253))) {
        return false;
    }
    if (host) {
        size_t at = 0, n = strlen(host);
        if (port != 22) { target[at++] = '['; }
        memcpy(target + at, host, n);
        at += n;
        if (port != 22) {
            target[at++] = ']';
            target[at++] = ':';
            char digits[5];
            size_t used = 0;
            do {
                digits[used++] = (char)('0' + port % 10);
                port /= 10;
            } while (port);
            while (used) { target[at++] = digits[--used]; }
        }
        target[at] = 0;
    }
    const uint8_t *line = data, *end = line + bytes;
    struct ssh_fields seen[32];
    size_t rows = 0;
    bool found = false;
    while (line < end) {
        const uint8_t *next = memchr(line, '\n', (size_t)(end - line));
        const uint8_t *limit = next ? next : end;
        if (limit > line && limit[-1] == '\r') { --limit; }
        struct ssh_fields name = host_word(&line, limit);
        if (name.n && name.p[0] != '#') {
            if (rows == sizeof(seen) / sizeof(seen[0]) || !host_field(name) ||
                !ssh_equal(host_word(&line, limit), key_name)) {
                return false;
            }
            for (size_t i = 0; i < rows; ++i) {
                if (seen[i].n == name.n && !memcmp(seen[i].p, name.p, name.n)) { return false; }
            }
            seen[rows++] = name;
            uint8_t candidate[64];
            if (!decode_host_key(host_word(&line, limit), candidate)) { return false; }
            if (host && ssh_equal(name, target)) {
                memcpy(key, candidate, 64);
                found = true;
            }
        }
        line = next ? next + 1 : end;
    }
    return host ? found : rows != 0;
}
