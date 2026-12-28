#include "tls13_client.h"
#include "tls13_keys.h"
#include "aes_gcm.h"
#include "chacha_aead.h"
#include "p256.h"
#include "x25519.h"
#include "crypto.h"
#include "trust_time.h"
#include <stdint.h>
#include <string.h>

enum { CCS = 20, ALERT = 21, HANDSHAKE = 22, APPLICATION = 23, TAG_BYTES = 16 };
enum {
    RECORD_HEADER = 5,
    RECORD_MAX = TLS13_TRANSCRIPT_MAX + 256,
    RECORD_LARGE_MAX = TLS13_LARGE_RECORD_BYTES - RECORD_HEADER,
    RECORD_COUNT_MAX = 64
};
struct record {
    unsigned char *data;
    size_t cap, size;
    unsigned type;
};
static const unsigned char http11_extension[] = {0, 16, 0, 11, 0, 9, 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
static const unsigned char h2_extension[] = {0, 16, 0, 5, 0, 3, 2, 'h', '2'};
enum alpn_offer { ALPN_NONE, ALPN_HTTP11, ALPN_H2 };

static void copy_bytes(unsigned char *to, const unsigned char *from, size_t n)
{
    for (size_t i = 0; i < n; ++i) { to[i] = from[i]; }
}

static unsigned u16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }

static void put16(unsigned char *p, size_t n)
{
    p[0] = (unsigned char)(n >> 8);
    p[1] = (unsigned char)n;
}

static void put32(unsigned char *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(n >> (24 - 8 * i)); }
}

static uint32_t u32(const unsigned char *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | u16(p + 2); }

static size_t message_bytes(const unsigned char *p) { return 4 + ((size_t)p[1] << 16) + ((size_t)p[2] << 8) + p[3]; }

static size_t hostname_bytes(const char *name)
{
    if (!name) { return 0; }
    size_t n = 0, label = 0;
    for (; n < 254 && name[n]; ++n) {
        unsigned char c = (unsigned char)name[n];
        if (c == '.') {
            if (!label || name[n - 1] == '-') { return 0; }
            label = 0;
        } else {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c == '-' && label)) ||
                ++label > 63) {
                return 0;
            }
        }
    }
    return n <= 253 && label && name[n - 1] != '-' ? n : 0;
}

static size_t client_hello(
    unsigned char *out, const unsigned char random[64], const unsigned char p256_share[64],
    const unsigned char x25519_share[32], const char *name, size_t name_bytes, enum alpn_offer http,
    const struct tls13_session *session, uint64_t now)
{
    static const unsigned char suites[] = {0, 6, 0x13, 1, 0x13, 2, 0x13, 3, 1, 0};
    static const unsigned char extensions[] = {
        0, 43, 0, 3,   2, 3,   4, /* supported_versions */
        0, 10, 0, 6,   0, 4,   0, 29, 0, 23, /* supported_groups */
        0, 13, 0, 14,  0, 12,  4, 3,  5, 3,  8, 7, 8, 4, 8, 5, 8, 6, /* signature_algorithms */
        0, 50, 0, 22,  0, 20,  4, 3,  5, 3,  6, 3, 8, 7, 8, 4, 8, 5,
        8, 6,  4, 1,   5, 1,   6, 1, /* signature_algorithms_cert */
        0, 51, 0, 107, 0, 105, 0, 29, 0, 32 /* key_share and first entry */
    };
    size_t at = 71 + sizeof(suites);
    size_t alpn_bytes = http == ALPN_H2 ? sizeof(h2_extension) : http == ALPN_HTTP11 ? sizeof(http11_extension) : 0;
    size_t bytes = at + 2 + sizeof(extensions) + 32 + 5 + 64 + 9 + name_bytes + alpn_bytes;
    size_t h = session ? tls13_hash_size(session->suite) : 0, ticket = session ? session->ticket_bytes : 0;
    if (session) { bytes += 6; }
    if (ticket) { bytes += 15 + ticket + h; }
    out[0] = 1;
    out[1] = 0;
    put16(out + 2, bytes - 4);
    out[4] = 3;
    out[5] = 3;
    copy_bytes(out + 6, random, 32);
    out[38] = 32;
    copy_bytes(out + 39, random + 32, 32);
    copy_bytes(out + 71, suites, sizeof(suites));
    put16(out + at, bytes - at - 2);
    at += 2;
    copy_bytes(out + at, extensions, sizeof(extensions));
    at += sizeof(extensions);
    copy_bytes(out + at, x25519_share, 32);
    at += 32;
    put16(out + at, TLS13_P256);
    put16(out + at + 2, 65);
    out[at + 4] = 4;
    at += 5;
    copy_bytes(out + at, p256_share, 64);
    at += 64;
    if (alpn_bytes) {
        copy_bytes(out + at, http == ALPN_H2 ? h2_extension : http11_extension, alpn_bytes);
        at += alpn_bytes;
    }
    put16(out + at, 0);
    put16(out + at + 2, name_bytes + 5);
    put16(out + at + 4, name_bytes + 3);
    out[at + 6] = 0;
    put16(out + at + 7, name_bytes);
    copy_bytes(out + at + 9, (const unsigned char *)name, name_bytes);
    at += 9 + name_bytes;
    if (session) {
        static const unsigned char mode[] = {0, 45, 0, 2, 1, 1}; /* psk_dhe_ke */
        copy_bytes(out + at, mode, sizeof(mode));
        at += sizeof(mode);
    }
    if (ticket) {
        put16(out + at, 41);
        put16(out + at + 2, 11 + ticket + h);
        put16(out + at + 4, 6 + ticket);
        put16(out + at + 6, ticket);
        copy_bytes(out + at + 8, session->ticket, ticket);
        put32(out + at + 8 + ticket, (uint32_t)((now - session->issued) * 1000) + session->age_add);
        at += 12 + ticket;
        put16(out + at, h + 1);
        out[at + 2] = (unsigned char)h;
        if (!tls13_psk_binder(session->suite, session->psk, out, at, out + at + 3)) { return 0; }
        at += 3 + h;
    }
    return at;
}

static enum tls13_client_result receive_record(const struct tls13_io *io, struct record *record, bool legacy)
{
    if (!io->read_exact(io->context, record->data, RECORD_HEADER)) { return TLS13_CLIENT_IO; }
    record->type = record->data[0];
    record->size = u16(record->data + 3);
    unsigned version = u16(record->data + 1);
    if ((version != 0x0303 && !(legacy && version == 0x0301)) || !record->size || record->size > record->cap) {
        return TLS13_CLIENT_RECORD;
    }
    return io->read_exact(io->context, record->data + RECORD_HEADER, record->size) ? TLS13_CLIENT_OK : TLS13_CLIENT_IO;
}
static enum tls13_client_result receive(const struct tls13_io *io, struct record *record)
{ return receive_record(io, record, false); }

static void record_header(struct record *record, unsigned type, unsigned version, size_t bytes)
{
    record->data[0] = (unsigned char)type;
    put16(record->data + 1, version);
    put16(record->data + 3, bytes);
}

static bool traffic_keys(struct tls13_traffic *out, unsigned suite, const unsigned char *secret)
{
    out->sequence = 0;
    out->chacha = suite == TLS13_CHACHA20_POLY1305_SHA256;
    out->key_bytes = suite == TLS13_AES_128_GCM_SHA256 ? 16 : 32;
    return tls13_suite_expand(suite, secret, "key", NULL, 0, out->key, out->key_bytes) &&
        tls13_suite_expand(suite, secret, "iv", NULL, 0, out->iv, sizeof(out->iv));
}

static void record_nonce(struct tls13_traffic *keys, unsigned char nonce[12])
{
    copy_bytes(nonce, keys->iv, sizeof(keys->iv));
    for (unsigned i = 0; i < 8; ++i) { nonce[11 - i] ^= (unsigned char)(keys->sequence >> (8 * i)); }
    ++keys->sequence;
}

static bool unprotect(struct record *record, struct tls13_traffic *keys)
{
    if (record->type != APPLICATION || record->size <= TAG_BYTES || keys->sequence == UINT64_MAX) { return false; }
    unsigned char nonce[12], *payload = record->data + RECORD_HEADER;
    size_t bytes = record->size - TAG_BYTES;
    record_nonce(keys, nonce);
    bool valid = keys->chacha
        ? chacha_open(keys->key, nonce, record->data, RECORD_HEADER, payload, bytes, payload + bytes)
        : aes_gcm_open(keys->key, keys->key_bytes, nonce, record->data, RECORD_HEADER, payload, bytes, payload + bytes);
    if (!valid) { return false; }
    while (bytes && !payload[bytes - 1]) { --bytes; }
    if (!bytes) { return false; }
    record->type = payload[bytes - 1];
    record->size = bytes - 1;
    return true;
}

static bool send_protected(
    const struct tls13_io *io, struct record *record, struct tls13_traffic *keys, unsigned type, const void *data,
    size_t bytes)
{
    unsigned char nonce[12], *payload = record->data + RECORD_HEADER;
    size_t encrypted = bytes + 1 + TAG_BYTES;
    if (bytes > record->cap - 1 - TAG_BYTES || keys->sequence == UINT64_MAX) { return false; }
    record_header(record, APPLICATION, 0x0303, encrypted);
    copy_bytes(payload, data, bytes);
    payload[bytes] = (unsigned char)type;
    record_nonce(keys, nonce);
    if (keys->chacha) {
        chacha_seal(keys->key, nonce, record->data, RECORD_HEADER, payload, bytes + 1, payload + bytes + 1);
    } else if (!aes_gcm_seal(
                   keys->key, keys->key_bytes, nonce, record->data, RECORD_HEADER, payload, bytes + 1,
                   payload + bytes + 1)) {
        return false;
    }
    return io->write_all(io->context, record->data, RECORD_HEADER + encrypted);
}

static enum tls13_client_result
read_hello(const struct tls13_io *io, struct record *record, unsigned char *transcript, size_t *length, bool legacy)
{
    size_t start = *length;
    while (*length - start < 4 || *length - start < message_bytes(transcript + start)) {
        enum tls13_client_result r = receive_record(io, record, legacy && *length == start);
        if (r != TLS13_CLIENT_OK) { return r; }
        if (record->type != HANDSHAKE || record->size > TLS13_TRANSCRIPT_MAX - *length) { return TLS13_CLIENT_HELLO; }
        copy_bytes(transcript + *length, record->data + RECORD_HEADER, record->size);
        *length += record->size;
    }
    return *length - start == message_bytes(transcript + start) ? TLS13_CLIENT_OK : TLS13_CLIENT_HELLO;
}

static bool server_extensions(const unsigned char *p, size_t bytes, enum alpn_offer http, bool *selected)
{
    if (bytes < 2 || u16(p) != bytes - 2) { return false; }
    p += 2;
    bytes -= 2;
    bool sni = false, groups = false;
    const unsigned char *offer = http == ALPN_H2 ? h2_extension : http11_extension;
    size_t offer_bytes = (http == ALPN_H2 ? sizeof(h2_extension) : sizeof(http11_extension)) - 4;
    while (bytes) {
        if (bytes < 4) { return false; }
        unsigned type = u16(p), n = u16(p + 2);
        p += 4;
        bytes -= 4;
        if (n > bytes) { return false; }
        if (type == 0 && !sni && !n) {
            sni = true;
        } else if (type == 10 && !groups && n >= 4 && !(n & 1) && u16(p) == n - 2) {
            groups = true;
        } else if (type == 16 && http && !*selected && n == offer_bytes && crypto_equal(p, offer + 4, n)) {
            *selected = true;
        } else {
            return false;
        }
        p += n;
        bytes -= n;
    }
    return http != ALPN_H2 || *selected;
}

static enum tls13_client_result read_server_flight(
    const struct tls13_io *io, struct record *record, struct tls13_traffic *keys, unsigned char *transcript,
    size_t *length, enum alpn_offer http, bool *selected, bool resumed, size_t *finished_at, size_t *request_at)
{
    static const unsigned char full[] = {8, 11, 15, 20}, abbreviated[] = {8, 20};
    const unsigned char *order = resumed ? abbreviated : full;
    size_t messages = resumed ? sizeof(abbreviated) : sizeof(full);
    size_t cursor = *length, index = 0;
    bool ccs = false;
    for (unsigned records = 0; records < RECORD_COUNT_MAX; ++records) {
        enum tls13_client_result r = receive(io, record);
        if (r != TLS13_CLIENT_OK) { return r; }
        if (record->type == CCS && !ccs && !keys->sequence && record->size == 1 && record->data[RECORD_HEADER] == 1) {
            ccs = true;
            continue;
        }
        if (!unprotect(record, keys) || record->type != HANDSHAKE || !record->size ||
            record->size > TLS13_TRANSCRIPT_MAX - *length) {
            return TLS13_CLIENT_RECORD;
        }
        copy_bytes(transcript + *length, record->data + RECORD_HEADER, record->size);
        *length += record->size;
        while (*length - cursor >= 4) {
            size_t message = message_bytes(transcript + cursor);
            /* A full handshake may carry a CertificateRequest before Certificate. */
            if (!resumed && index == 1 && transcript[cursor] == 13 && !*request_at) {
                if (message > TLS13_TRANSCRIPT_MAX - cursor) { return TLS13_CLIENT_AUTH; }
                if (message > *length - cursor) { break; }
                *request_at = cursor;
                cursor += message;
                continue;
            }
            if (transcript[cursor] != order[index] || message > TLS13_TRANSCRIPT_MAX - cursor) {
                return TLS13_CLIENT_AUTH;
            }
            if (message > *length - cursor) { break; }
            if (!index && !server_extensions(transcript + cursor + 4, message - 4, http, selected)) {
                return TLS13_CLIENT_HELLO;
            }
            if (index + 1 == messages && finished_at) { *finished_at = cursor; }
            cursor += message;
            if (++index == messages) { return cursor == *length ? TLS13_CLIENT_OK : TLS13_CLIENT_AUTH; }
        }
    }
    return TLS13_CLIENT_RECORD;
}

static enum tls13_client_result read_response(
    const struct tls13_io *io, struct record *record, struct tls13_traffic *keys, unsigned char *pending,
    tls13_response_fn response, void *context, unsigned max_records)
{
    size_t buffered = 0;
    for (unsigned records = 0; records < max_records; ++records) {
        enum tls13_client_result r = receive(io, record);
        if (r != TLS13_CLIENT_OK) { return r; }
        if (!unprotect(record, keys)) { return TLS13_CLIENT_RECORD; }
        const unsigned char *payload = record->data + RECORD_HEADER;
        if (record->type == HANDSHAKE) {
            /* Ignore authenticated NewSessionTicket messages. No resumption. */
            if (!record->size || record->size > TLS13_TRANSCRIPT_MAX - buffered) { return TLS13_CLIENT_RECORD; }
            copy_bytes(pending + buffered, payload, record->size);
            buffered += record->size;
            size_t cursor = 0;
            while (buffered - cursor >= 4) {
                size_t ticket = message_bytes(pending + cursor);
                if (pending[cursor] != 4 || ticket < 17 || ticket > TLS13_TRANSCRIPT_MAX) {
                    return TLS13_CLIENT_RECORD;
                }
                if (ticket > buffered - cursor) { break; }
                cursor += ticket;
            }
            buffered -= cursor;
            copy_bytes(pending, pending + cursor, buffered);
            continue;
        }
        if (buffered) { return TLS13_CLIENT_RECORD; }
        if (record->type == ALERT && record->size == 2 && payload[0] == 1 && !payload[1]) {
            return response(context, NULL, 0) ? TLS13_CLIENT_OK : TLS13_CLIENT_RESPONSE;
        }
        if (record->type != APPLICATION) { return TLS13_CLIENT_RECORD; }
        if (record->size && !response(context, payload, record->size)) { return TLS13_CLIENT_RESPONSE; }
    }
    return TLS13_CLIENT_RECORD;
}

static enum tls13_client_result start(
    const struct tls13_io *io, struct record *record, unsigned char *transcript, size_t *length, const char *name,
    size_t name_bytes, struct tls13_key_schedule *secrets, unsigned *group, enum alpn_offer http,
    const struct tls13_session *session, uint64_t now, bool *resumed)
{
    static const unsigned char base[32] = {9};
    unsigned char scalar[32], xscalar[32], random[64], point[64], xpoint[32], digest[TLS13_HASH_MAX];
    enum tls13_client_result result = TLS13_CLIENT_RANDOM;
    bool valid = false;
    for (unsigned attempt = 0; attempt < 4 && !valid; ++attempt) {
        if (!io->random(io->context, scalar, sizeof(scalar))) { goto done; }
        valid = p256_scalar_valid(scalar);
    }
    if (!valid || !io->random(io->context, random, sizeof(random)) ||
        !io->random(io->context, xscalar, sizeof(xscalar)) || !x25519(xscalar, base, xpoint)) {
        goto done;
    }
    p256_generator(point);
    if (!p256_multiply(scalar, point, point)) { goto done; }
    *length = client_hello(transcript, random, point, xpoint, name, name_bytes, http, session, now);
    if (!*length) { goto done; }
    record_header(record, HANDSHAKE, 0x0301, *length);
    copy_bytes(record->data + RECORD_HEADER, transcript, *length);
    if (!io->write_all(io->context, record->data, RECORD_HEADER + *length)) {
        result = TLS13_CLIENT_IO;
        goto done;
    }
    result = read_hello(io, record, transcript, length, false);
    if (result != TLS13_CLIENT_OK) { goto done; }
    result = TLS13_CLIENT_HELLO;
    struct tls13_server_params peer;
    if (!tls13_server_parameters(transcript, *length, &peer)) { goto done; }
    if (peer.resumed && (!session || !session->ticket_bytes || session->suite != peer.suite)) { goto done; }
    bool derived =
        peer.group == TLS13_X25519 ? x25519(xscalar, peer.share, point) : p256_multiply(scalar, peer.share, point);
    if (!derived) { goto done; }
    tls13_suite_hash(peer.suite, transcript, *length, digest);
    if (tls13_handshake_psk(peer.suite, point, digest, peer.resumed ? session->psk : NULL, secrets)) {
        if (group) { *group = peer.group; }
        if (resumed) { *resumed = peer.resumed; }
        result = TLS13_CLIENT_OK;
    }
done:
    crypto_wipe(scalar, sizeof(scalar));
    crypto_wipe(xscalar, sizeof(xscalar));
    crypto_wipe(random, sizeof(random));
    crypto_wipe(point, sizeof(point));
    return result;
}

static enum tls13_client_result request_with_record(
    const struct tls13_io *io, const char *name, tls13_trust_fn trust, void *trust_context, const void *request,
    size_t bytes, tls13_response_fn response, void *response_context, unsigned char *record_buf, size_t record_cap,
    unsigned max_records, enum tls13_auth_result *auth)
{
    size_t name_bytes = hostname_bytes(name), length = 0;
    if (!io || !io->read_exact || !io->write_all || !io->random || !name_bytes || !trust || !request || !bytes ||
        bytes > 1024 || !response || !record_buf || record_cap < RECORD_MAX || !max_records || !auth) {
        return TLS13_CLIENT_ARGUMENT;
    }
    *auth = TLS13_AUTH_FORMAT;
    unsigned char transcript[TLS13_TRANSCRIPT_MAX], digest[TLS13_HASH_MAX], finished[4 + TLS13_HASH_MAX] = {20},
                                                                                         secret[TLS13_HASH_MAX];
    struct record record = {.data = record_buf, .cap = record_cap};
    struct tls13_key_schedule secrets;
    struct tls13_traffic server, client;
    bool selected = false;
    enum tls13_client_result result =
        start(io, &record, transcript, &length, name, name_bytes, &secrets, NULL, false, NULL, 0, NULL);
    if (result != TLS13_CLIENT_OK) { goto done; }
    unsigned suite = secrets.suite;
    size_t hash_bytes = tls13_hash_size(suite);
    result = TLS13_CLIENT_RECORD;
    if (!traffic_keys(&server, suite, secrets.server) || !traffic_keys(&client, suite, secrets.client)) { goto done; }
    size_t request_at = 0;
    result = read_server_flight(io, &record, &server, transcript, &length, false, &selected, false, NULL, &request_at);
    /* This pinned request path has no client certificate to offer. */
    if (result == TLS13_CLIENT_OK && request_at) { result = TLS13_CLIENT_AUTH; }
    if (result != TLS13_CLIENT_OK) { goto done; }
    *auth = tls13_authenticate_peer(
        transcript, length, secrets.server, hash_bytes, name, trust, trust_context, NULL, NULL, NULL);
    result = TLS13_CLIENT_AUTH;
    if (*auth != TLS13_AUTH_OK) { goto done; }
    tls13_suite_hash(suite, transcript, length, digest);
    finished[3] = (unsigned char)hash_bytes;
    result = TLS13_CLIENT_IO;
    if (!tls13_suite_finished(suite, secrets.client, digest, finished + 4) ||
        !send_protected(io, &record, &client, HANDSHAKE, finished, 4 + hash_bytes)) {
        goto done;
    }
    if (!tls13_suite_expand(suite, secrets.master, "s ap traffic", digest, hash_bytes, secret, hash_bytes) ||
        !traffic_keys(&server, suite, secret) ||
        !tls13_suite_expand(suite, secrets.master, "c ap traffic", digest, hash_bytes, secret, hash_bytes) ||
        !traffic_keys(&client, suite, secret) || !send_protected(io, &record, &client, APPLICATION, request, bytes)) {
        goto done;
    }
    result = read_response(io, &record, &server, transcript, response, response_context, max_records);
    if (result == TLS13_CLIENT_OK) {
        static const unsigned char close_notify[] = {1, 0};
        if (!send_protected(io, &record, &client, ALERT, close_notify, sizeof(close_notify))) {
            result = TLS13_CLIENT_IO;
        }
    }
done:
    crypto_wipe(&secrets, sizeof(secrets));
    crypto_wipe(&server, sizeof(server));
    crypto_wipe(&client, sizeof(client));
    crypto_wipe(secret, sizeof(secret));
    crypto_wipe(finished, sizeof(finished));
    crypto_wipe(record_buf, RECORD_HEADER + record_cap);
    return result;
}

enum tls13_client_result tls13_request(
    const struct tls13_io *io, const char *name, tls13_trust_fn trust, void *trust_context, const void *request,
    size_t bytes, tls13_response_fn response, void *response_context, enum tls13_auth_result *auth)
{
    unsigned char record_buf[RECORD_HEADER + RECORD_MAX];
    return request_with_record(
        io, name, trust, trust_context, request, bytes, response, response_context, record_buf, RECORD_MAX,
        RECORD_COUNT_MAX, auth);
}

enum tls13_client_result tls13_request_large(
    const struct tls13_io *io, const char *name, tls13_trust_fn trust, void *trust_context, const void *request,
    size_t bytes, tls13_response_fn response, void *response_context, void *record_buffer, size_t record_buffer_bytes,
    unsigned max_records, enum tls13_auth_result *auth)
{
    if (!record_buffer || record_buffer_bytes < RECORD_HEADER + RECORD_MAX || !max_records) {
        return TLS13_CLIENT_ARGUMENT;
    }
    size_t cap = record_buffer_bytes - RECORD_HEADER;
    if (cap > RECORD_LARGE_MAX) { cap = RECORD_LARGE_MAX; }
    return request_with_record(
        io, name, trust, trust_context, request, bytes, response, response_context, record_buffer, cap, max_records,
        auth);
}

struct echo {
    const unsigned char *message;
    size_t size, received;
};

static bool verify_echo(void *context, const unsigned char *data, size_t bytes)
{
    struct echo *echo = context;
    if (!data) { return echo->received == echo->size; }
    if (bytes > echo->size - echo->received || !crypto_equal(data, echo->message + echo->received, bytes)) {
        return false;
    }
    echo->received += bytes;
    return true;
}

enum tls13_client_result tls13_echo(
    const struct tls13_io *io, const char *name, tls13_trust_fn trust, void *trust_context, const void *message,
    size_t bytes, enum tls13_auth_result *auth)
{
    if (bytes > TLS13_ECHO_MAX) { return TLS13_CLIENT_ARGUMENT; }
    struct echo echo = {message, bytes, 0};
    enum tls13_client_result result =
        tls13_request(io, name, trust, trust_context, message, bytes, verify_echo, &echo, auth);
    return result == TLS13_CLIENT_RESPONSE ? TLS13_CLIENT_ECHO : result;
}

static bool channel_io(struct tls13_channel *channel, const struct tls13_io *io)
{
    if (!channel || !io || !io->read_exact || !io->write_all || !io->random) { return false; }
    *channel = (struct tls13_channel){.io = *io};
    return true;
}

static bool application_keys(
    struct tls13_channel *channel, const struct tls13_key_schedule *keys, const unsigned char *hash, bool server)
{
    unsigned char secret[TLS13_HASH_MAX];
    size_t bytes = tls13_hash_size(keys->suite);
    bool ok = tls13_suite_expand(keys->suite, keys->master, "s ap traffic", hash, bytes, secret, bytes) &&
        traffic_keys(server ? &channel->tx : &channel->rx, keys->suite, secret) &&
        tls13_suite_expand(keys->suite, keys->master, "c ap traffic", hash, bytes, secret, bytes) &&
        traffic_keys(server ? &channel->rx : &channel->tx, keys->suite, secret);
    channel->suite = keys->suite;
    crypto_wipe(secret, sizeof(secret));
    channel->active = ok;
    return ok;
}

/* The client's Certificate and, with an identity the server accepts, its
 * CertificateVerify (RFC 8446 4.4.2-4.4.3), appended to the transcript. */
static bool client_certificate(
    unsigned char *transcript, size_t *length, size_t request_at, unsigned suite, const struct tls13_identity *identity)
{
    bool ecdsa_p256;
    if (!tls13_certificate_request(
            transcript + request_at + 4, message_bytes(transcript + request_at) - 4, &ecdsa_p256)) {
        return false;
    }
    if (!ecdsa_p256 || !identity || !identity->chain || !identity->sign || identity->count > TLS13_CERT_CHAIN_MAX) {
        identity = NULL;
    }
    size_t at = *length, list_bytes = 0, count = identity ? identity->count : 0;
    for (size_t i = 0; i < count; ++i) {
        if (!identity->chain[i].der || !identity->chain[i].bytes || identity->chain[i].bytes > PINNED_CERT_MAX) {
            return false;
        }
        list_bytes += identity->chain[i].bytes + 5;
    }
    if (at + 8 + list_bytes + 8 + 72 > TLS13_TRANSCRIPT_MAX - 4 - TLS13_HASH_MAX) { return false; }
    transcript[at] = 11;
    transcript[at + 1] = (unsigned char)((list_bytes + 4) >> 16);
    put16(transcript + at + 2, list_bytes + 4);
    transcript[at + 4] = 0;
    transcript[at + 5] = (unsigned char)(list_bytes >> 16);
    put16(transcript + at + 6, list_bytes);
    at += 8;
    for (size_t i = 0; i < count; ++i) {
        const struct tls13_certificate *cert = &identity->chain[i];
        transcript[at] = (unsigned char)(cert->bytes >> 16);
        put16(transcript + at + 1, cert->bytes);
        copy_bytes(transcript + at + 3, cert->der, cert->bytes);
        at += 3 + cert->bytes;
        put16(transcript + at, 0);
        at += 2;
    }
    if (count) {
        unsigned char hash[TLS13_HASH_MAX], digest[32], signature[72];
        size_t signed_bytes = sizeof(signature);
        tls13_suite_hash(suite, transcript, at, hash);
        tls13_certificate_verify_digest("TLS 1.3, client CertificateVerify", hash, tls13_hash_size(suite), digest);
        if (!identity->sign(identity->context, digest, signature, &signed_bytes) || signed_bytes < 8 ||
            signed_bytes > sizeof(signature)) {
            return false;
        }
        transcript[at] = 15;
        transcript[at + 1] = 0;
        put16(transcript + at + 2, signed_bytes + 4);
        put16(transcript + at + 4, TLS13_ECDSA_P256_SHA256);
        put16(transcript + at + 6, signed_bytes);
        copy_bytes(transcript + at + 8, signature, signed_bytes);
        at += 8 + signed_bytes;
    }
    *length = at;
    return true;
}

static bool trust_id(const struct tls13_roots *roots, unsigned char digest[32])
{
    if (!roots || !roots->anchors || !roots->count || roots->count > TLS13_CERT_CHAIN_MAX ||
        roots->now < UTC_FIRST_SET) {
        return false;
    }
    struct sha256 hash;
    sha256_init(&hash);
    for (size_t i = 0; i < roots->count; ++i) {
        const struct tls13_certificate *anchor = roots->anchors + i;
        if (!anchor->der || !anchor->bytes || anchor->bytes > PINNED_CERT_MAX) { return false; }
        unsigned char length[2];
        put16(length, anchor->bytes);
        sha256_update(&hash, length, sizeof(length));
        sha256_update(&hash, anchor->der, anchor->bytes);
    }
    sha256_final(&hash, digest);
    return true;
}

static enum tls13_client_result connect_profile(
    struct tls13_channel *channel, const struct tls13_io *io, const char *host, tls13_trust_fn trust, void *context,
    const struct tls13_roots *roots, enum tls13_auth_result *auth, enum alpn_offer http, struct tls13_session *session,
    unsigned port)
{
    size_t host_bytes = hostname_bytes(host), length = 0;
    if (!host_bytes || !auth || (!trust && !roots) || !channel_io(channel, io)) { return TLS13_CLIENT_ARGUMENT; }
    *auth = TLS13_AUTH_FORMAT;
    unsigned char identity[32];
    if (session && (!port || port > 65535 || !trust_id(roots, identity))) { return TLS13_CLIENT_ARGUMENT; }
    uint64_t now = session ? roots->now : 0, valid_until = 0;
    if (session &&
        (session->ticket_bytes > TLS13_TICKET_MAX || !tls13_hash_size(session->suite) || now < session->issued ||
         now >= session->expires || now > session->valid_until || session->port != port ||
         !crypto_equal(session->host, host, host_bytes + 1) || !crypto_equal(session->trust_id, identity, 32))) {
        crypto_wipe(session, sizeof(*session));
    }
    unsigned char transcript[TLS13_TRANSCRIPT_MAX], hash[TLS13_HASH_MAX],
        finished[4 + TLS13_HASH_MAX] = {20}, rec_buf[RECORD_HEADER + RECORD_MAX];
    struct tls13_key_schedule keys;
    struct tls13_traffic peer, local;
    struct record record = {.data = rec_buf, .cap = RECORD_MAX};
    enum tls13_client_result status = start(
        io, &record, transcript, &length, host, host_bytes, &keys, &channel->group, http, session, now,
        &channel->resumed);
    if (status != TLS13_CLIENT_OK) { goto done; }
    unsigned suite = keys.suite;
    size_t hash_bytes = tls13_hash_size(suite);
    status = TLS13_CLIENT_RECORD;
    if (!traffic_keys(&peer, suite, keys.server) || !traffic_keys(&local, suite, keys.client)) { goto done; }
    size_t server_finished = 0, request_at = 0;
    bool selected = false;
    status = read_server_flight(
        io, &record, &peer, transcript, &length, http, &selected, channel->resumed, &server_finished, &request_at);
    if (status != TLS13_CLIENT_OK) { goto done; }
    channel->http11 = http == ALPN_HTTP11 && selected;
    if (channel->resumed) {
        unsigned char expected[TLS13_HASH_MAX];
        tls13_suite_hash(suite, transcript, server_finished, hash);
        bool ok = channel->http11 == session->http11 && length - server_finished == 4 + hash_bytes &&
            tls13_suite_finished(suite, keys.server, hash, expected) &&
            crypto_equal(expected, transcript + server_finished + 4, hash_bytes);
        crypto_wipe(expected, sizeof(expected));
        *auth = ok ? TLS13_AUTH_OK : TLS13_AUTH_FINISHED;
        valid_until = session->valid_until;
    } else {
        *auth = tls13_authenticate_peer(
            transcript, length, keys.server, hash_bytes, host, trust, context, roots, &channel->signature_scheme,
            &valid_until);
    }
    status = TLS13_CLIENT_AUTH;
    if (*auth != TLS13_AUTH_OK) { goto done; }
    /* Application keys come from the transcript through server Finished. */
    tls13_suite_hash(suite, transcript, length, hash);
    unsigned char client_hash[TLS13_HASH_MAX];
    size_t client_flight = length;
    copy_bytes(client_hash, hash, hash_bytes);
    if (request_at) {
        if (!client_certificate(transcript, &length, request_at, suite, roots ? roots->identity : NULL)) { goto done; }
        tls13_suite_hash(suite, transcript, length, client_hash);
    }
    finished[3] = (unsigned char)hash_bytes;
    status = TLS13_CLIENT_IO;
    if (tls13_suite_finished(suite, keys.client, client_hash, finished + 4) &&
        (length == client_flight ||
         send_protected(io, &record, &local, HANDSHAKE, transcript + client_flight, length - client_flight)) &&
        send_protected(io, &record, &local, HANDSHAKE, finished, 4 + hash_bytes) &&
        application_keys(channel, &keys, hash, false)) {
        status = TLS13_CLIENT_OK;
        if (session) {
            /* The resumption master includes the client Finished message. */
            if (length + 4 + hash_bytes <= sizeof(transcript)) {
                copy_bytes(transcript + length, finished, 4 + hash_bytes);
                tls13_suite_hash(suite, transcript, length + 4 + hash_bytes, hash);
                if (tls13_suite_expand(
                        suite, keys.master, "res master", hash, hash_bytes, channel->resumption_master, hash_bytes)) {
                    channel->session = session;
                    channel->session_now = now;
                }
            }
            crypto_wipe(session, sizeof(*session));
            copy_bytes((unsigned char *)session->host, (const unsigned char *)host, host_bytes + 1);
            copy_bytes(session->trust_id, identity, sizeof(identity));
            session->port = port;
            session->suite = suite;
            session->http11 = channel->http11;
            session->valid_until = valid_until;
        }
    }
done:
    crypto_wipe(&keys, sizeof(keys));
    crypto_wipe(&peer, sizeof(peer));
    crypto_wipe(&local, sizeof(local));
    crypto_wipe(finished, sizeof(finished));
    crypto_wipe(rec_buf, sizeof(rec_buf));
    if (status != TLS13_CLIENT_OK) {
        crypto_wipe(channel, sizeof(*channel));
        if (session) { crypto_wipe(session, sizeof(*session)); }
    }
    return status;
}

enum tls13_client_result tls13_connect(
    struct tls13_channel *channel, const struct tls13_io *io, const char *host, tls13_trust_fn trust, void *context,
    const struct tls13_roots *roots, enum tls13_auth_result *auth)
{ return connect_profile(channel, io, host, trust, context, roots, auth, ALPN_NONE, NULL, 0); }

enum tls13_client_result tls13_connect_http(
    struct tls13_channel *channel, const struct tls13_io *io, const char *host, tls13_trust_fn trust, void *context,
    const struct tls13_roots *roots, enum tls13_auth_result *auth)
{ return connect_profile(channel, io, host, trust, context, roots, auth, ALPN_HTTP11, NULL, 0); }

enum tls13_client_result tls13_connect_h2(
    struct tls13_channel *channel, const struct tls13_io *io, const char *host, const struct tls13_roots *roots,
    enum tls13_auth_result *auth)
{ return connect_profile(channel, io, host, NULL, NULL, roots, auth, ALPN_H2, NULL, 0); }

enum tls13_client_result tls13_connect_http_cached(
    struct tls13_channel *channel, const struct tls13_io *io, const char *host, unsigned port,
    const struct tls13_roots *roots, struct tls13_session *session, enum tls13_auth_result *auth)
{ return connect_profile(channel, io, host, NULL, NULL, roots, auth, ALPN_HTTP11, session, port); }

struct client_params {
    const unsigned char *session, *share;
    size_t session_bytes;
    bool http11;
};
static bool contains16(const unsigned char *list, size_t bytes, unsigned value)
{
    if (bytes & 1) { return false; }
    for (size_t i = 0; i < bytes; i += 2) {
        if (u16(list + i) == value) { return true; }
    }
    return false;
}
static bool parse_client(const unsigned char *p, size_t bytes, struct client_params *out, bool http)
{
    if (bytes < 44 || p[0] != 1 || u16(p + 4) != 0x0303 || p[38] > 32 || p[38] > bytes - 41) { return false; }
    out->session = p + 39;
    out->session_bytes = p[38];
    out->share = NULL;
    size_t at = 39 + out->session_bytes, suites = u16(p + at);
    at += 2;
    if (suites > bytes - at || bytes - at - suites < 4 || !contains16(p + at, suites, 0x1301)) { return false; }
    at += suites;
    if (p[at] != 1 || p[at + 1] || u16(p + at + 2) != bytes - at - 4) { return false; }
    at += 4;
    bool version = false, signature = false, groups = false, shares = false, alpn = false;
    while (at < bytes) {
        if (bytes - at < 4) { return false; }
        unsigned kind = u16(p + at);
        size_t length = u16(p + at + 2);
        at += 4;
        if (length > bytes - at) { return false; }
        const unsigned char *value = p + at;
        if (kind == 43) {
            if (version || length < 3 || value[0] != length - 1 || !contains16(value + 1, length - 1, 0x0304)) {
                return false;
            }
            version = true;
        } else if (kind == 13 || kind == 10) {
            bool *found = kind == 13 ? &signature : &groups;
            if (*found || length < 4 || u16(value) != length - 2 ||
                !contains16(value + 2, length - 2, kind == 13 ? 0x0403 : 23)) {
                return false;
            }
            *found = true;
        } else if (kind == 16 && http) {
            if (alpn || length < 4 || u16(value) != length - 2) { return false; }
            alpn = true;
            for (size_t pos = 2; pos < length;) {
                size_t count = value[pos++];
                if (!count || count > length - pos) { return false; }
                if (count == 8 && crypto_equal(value + pos, "http/1.1", 8)) { out->http11 = true; }
                pos += count;
            }
            if (!out->http11) { return false; }
        } else if (kind == 51) {
            if (shares || length < 2 || u16(value) != length - 2) { return false; }
            shares = true;
            for (size_t pos = 2; pos < length;) {
                if (length - pos < 4) { return false; }
                unsigned group = u16(value + pos), count = u16(value + pos + 2);
                pos += 4;
                if (!count || count > length - pos) { return false; }
                if (group == 23) {
                    if (out->share || count != 65 || value[pos] != 4) { return false; }
                    out->share = value + pos + 1;
                }
                pos += count;
            }
        }
        at += length;
    }
    return version && signature && groups && out->share;
}

static void put24(unsigned char *out, size_t size)
{
    out[0] = (unsigned char)(size >> 16);
    put16(out + 1, size);
}
static size_t make_server_hello(
    unsigned char *p, const struct client_params *client, const unsigned char random[32], const unsigned char point[64])
{
    p[0] = 2;
    put16(p + 4, 0x0303);
    copy_bytes(p + 6, random, 32);
    p[38] = (unsigned char)client->session_bytes;
    copy_bytes(p + 39, client->session, client->session_bytes);
    size_t at = 39 + client->session_bytes;
    put16(p + at, 0x1301);
    p[at + 2] = 0;
    put16(p + at + 3, 79);
    static const unsigned char extensions[] = {0, 43, 0, 2, 3, 4, 0, 51, 0, 69, 0, 23, 0, 65, 4};
    copy_bytes(p + at + 5, extensions, sizeof(extensions));
    at += 5 + sizeof(extensions);
    copy_bytes(p + at, point, 64);
    at += 64;
    put24(p + 1, at - 4);
    return at;
}
static bool server_flight(
    unsigned char *transcript, size_t *length, const struct tls13_identity *identity, const unsigned char secret[32],
    bool http11)
{
    /* CertificateRequest: empty context, signature_algorithms (task 590) */
    static const unsigned char request[] = {13, 0, 0, 21, 0, 0, 18, 0, 13, 0, 14, 0, 12,
                                            4,  3, 5, 3,  8, 4, 8,  5, 8,  6, 8,  7};
    unsigned char encrypted_extensions[] = {8, 0, 0, 2, 0, 0}, hash[32], signed_hash[32], signature[72];
    size_t begin = *length, at = begin + sizeof(encrypted_extensions), list_bytes = 0;
    size_t extension_bytes = http11 ? sizeof(http11_extension) : 0;
    for (size_t i = 0; i < identity->count; ++i) {
        const struct tls13_certificate *cert = &identity->chain[i];
        if (!cert->der || !cert->bytes || cert->bytes > PINNED_CERT_MAX) { return false; }
        list_bytes += cert->bytes + 5;
    }
    if (at + extension_bytes + sizeof(request) + 8 + list_bytes + 8 + sizeof(signature) + 36 > TLS13_TRANSCRIPT_MAX) {
        return false;
    }
    encrypted_extensions[3] = (unsigned char)(2 + extension_bytes);
    encrypted_extensions[5] = (unsigned char)extension_bytes;
    copy_bytes(transcript + begin, encrypted_extensions, sizeof(encrypted_extensions));
    copy_bytes(transcript + at, http11_extension, extension_bytes);
    at += extension_bytes;
    if (identity->clients) {
        copy_bytes(transcript + at, request, sizeof(request));
        at += sizeof(request);
    }
    transcript[at++] = 11;
    put24(transcript + at, list_bytes + 4);
    at += 3;
    transcript[at++] = 0;
    put24(transcript + at, list_bytes);
    at += 3;
    for (size_t i = 0; i < identity->count; ++i) {
        const struct tls13_certificate *cert = &identity->chain[i];
        put24(transcript + at, cert->bytes);
        at += 3;
        copy_bytes(transcript + at, cert->der, cert->bytes);
        at += cert->bytes;
        put16(transcript + at, 0);
        at += 2;
    }
    tls13_hash(transcript, at, hash);
    tls13_certificate_verify_hash(hash, signed_hash);
    size_t signed_bytes = sizeof(signature);
    if (!identity->sign(identity->context, signed_hash, signature, &signed_bytes) || signed_bytes < 8 ||
        signed_bytes > sizeof(signature)) {
        return false;
    }
    transcript[at++] = 15;
    put24(transcript + at, signed_bytes + 4);
    at += 3;
    put16(transcript + at, 0x0403);
    put16(transcript + at + 2, signed_bytes);
    at += 4;
    copy_bytes(transcript + at, signature, signed_bytes);
    at += signed_bytes;
    tls13_hash(transcript, at, hash);
    transcript[at++] = 20;
    put24(transcript + at, 32);
    at += 3;
    if (!tls13_suite_finished(TLS13_AES_128_GCM_SHA256, secret, hash, transcript + at)) { return false; }
    *length = at + 32;
    return true;
}

static enum tls13_client_result accept_profile(
    struct tls13_channel *channel, const struct tls13_io *io, const struct tls13_identity *identity, bool http)
{
    if (!identity || !identity->chain || !identity->count || identity->count > TLS13_CERT_CHAIN_MAX ||
        !identity->sign || (identity->clients && !identity->verify_client) || !channel_io(channel, io)) {
        return TLS13_CLIENT_ARGUMENT;
    }
    unsigned char transcript[TLS13_TRANSCRIPT_MAX], key[32], random[32], point[64], hash[32], finished[32],
        rec_buf[RECORD_HEADER + RECORD_MAX];
    struct record record = {.data = rec_buf, .cap = RECORD_MAX};
    struct tls13_key_schedule keys;
    struct tls13_traffic peer, local;
    size_t length = 0;
    enum tls13_client_result status = read_hello(io, &record, transcript, &length, true);
    if (status != TLS13_CLIENT_OK) { goto done; }
    struct client_params client = {0};
    status = TLS13_CLIENT_HELLO;
    if (length > TLS13_TRANSCRIPT_MAX - 160 || !parse_client(transcript, length, &client, http)) { goto done; }
    status = TLS13_CLIENT_RANDOM;
    bool valid = false;
    for (unsigned i = 0; i < 4 && !valid; ++i) {
        if (!io->random(io->context, key, sizeof(key))) { goto done; }
        valid = p256_scalar_valid(key);
    }
    if (!valid || !io->random(io->context, random, sizeof(random))) { goto done; }
    p256_generator(point);
    if (!p256_multiply(key, point, point)) { goto done; }
    size_t hello = make_server_hello(transcript + length, &client, random, point);
    record_header(&record, HANDSHAKE, 0x0303, hello);
    copy_bytes(record.data + RECORD_HEADER, transcript + length, hello);
    length += hello;
    status = TLS13_CLIENT_HELLO;
    if (!p256_multiply(key, client.share, point)) { goto done; }
    tls13_hash(transcript, length, hash);
    const unsigned suite = TLS13_AES_128_GCM_SHA256;
    if (!tls13_handshake_keys(suite, point, hash, &keys) || !traffic_keys(&local, suite, keys.server) ||
        !traffic_keys(&peer, suite, keys.client)) {
        goto done;
    }
    status = TLS13_CLIENT_IO;
    if (!io->write_all(io->context, record.data, RECORD_HEADER + hello)) { goto done; }
    size_t start = length;
    status = TLS13_CLIENT_AUTH;
    if (!server_flight(transcript, &length, identity, keys.server, client.http11)) { goto done; }
    status = TLS13_CLIENT_IO;
    if (!send_protected(io, &record, &local, HANDSHAKE, transcript + start, length - start)) { goto done; }
    tls13_hash(transcript, length, hash);
    /* The client flight: Certificate and CertificateVerify when requested,
     * then Finished, in one or more records. */
    size_t client_at = length, finished_at = 0;
    bool ccs = false;
    status = TLS13_CLIENT_AUTH;
    for (unsigned records = 0; records < 8 && !finished_at; ++records) {
        enum tls13_client_result r = receive(io, &record);
        if (r != TLS13_CLIENT_OK) {
            status = r;
            goto done;
        }
        if (record.type == CCS && !ccs && !peer.sequence && record.size == 1 && record.data[RECORD_HEADER] == 1) {
            ccs = true;
            continue;
        }
        if (!unprotect(&record, &peer) || record.type != HANDSHAKE || !record.size ||
            record.size > TLS13_TRANSCRIPT_MAX - length) {
            goto done;
        }
        copy_bytes(transcript + length, record.data + RECORD_HEADER, record.size);
        length += record.size;
        for (size_t cursor = client_at;
             length - cursor >= 4 && message_bytes(transcript + cursor) <= length - cursor;) {
            if (transcript[cursor] == 20) {
                if (cursor + 36 != length) { goto done; }
                finished_at = cursor;
                break;
            }
            if (!identity->clients || (transcript[cursor] != 11 && transcript[cursor] != 15)) { goto done; }
            cursor += message_bytes(transcript + cursor);
        }
    }
    if (!finished_at) { goto done; }
    if (identity->clients) {
        size_t verified_end = 0;
        if (identity->verify_client(
                transcript, client_at, finished_at, suite, identity->clients, channel->peer_certificate,
                &verified_end) != TLS13_AUTH_OK ||
            verified_end != finished_at) {
            goto done;
        }
    }
    unsigned char client_hash[32];
    tls13_hash(transcript, finished_at, client_hash);
    unsigned char *verify = transcript + finished_at;
    if (message_bytes(verify) == 36 && tls13_suite_finished(suite, keys.client, client_hash, finished) &&
        crypto_equal(verify + 4, finished, sizeof(finished)) && application_keys(channel, &keys, hash, true)) {
        channel->peer_authenticated = identity->clients != NULL;
        channel->group = TLS13_P256;
        channel->signature_scheme = TLS13_ECDSA_P256_SHA256;
        channel->http11 = client.http11;
        status = TLS13_CLIENT_OK;
    }
done:
    crypto_wipe(rec_buf, sizeof(rec_buf));
    crypto_wipe(&keys, sizeof(keys));
    crypto_wipe(&peer, sizeof(peer));
    crypto_wipe(&local, sizeof(local));
    crypto_wipe(key, sizeof(key));
    crypto_wipe(point, sizeof(point));
    crypto_wipe(finished, sizeof(finished));
    if (status != TLS13_CLIENT_OK) { crypto_wipe(channel, sizeof(*channel)); }
    return status;
}

enum tls13_client_result
tls13_accept(struct tls13_channel *channel, const struct tls13_io *io, const struct tls13_identity *identity)
{ return accept_profile(channel, io, identity, false); }

enum tls13_client_result
tls13_accept_http(struct tls13_channel *channel, const struct tls13_io *io, const struct tls13_identity *identity)
{ return accept_profile(channel, io, identity, true); }

static void store_ticket(struct tls13_channel *channel)
{
    const unsigned char *p = channel->ticket_message;
    size_t bytes = channel->ticket_used;
    if (bytes < 13) { return; }
    uint32_t lifetime = u32(p), age_add = u32(p + 4);
    size_t nonce_bytes = p[8], at = 9 + nonce_bytes;
    if (!lifetime || lifetime > 604800 || at + 4 > bytes) { return; }
    size_t ticket = u16(p + at);
    at += 2;
    if (!ticket || ticket > TLS13_TICKET_MAX || ticket > bytes - at - 2) { return; }
    size_t extensions = at + ticket;
    if (u16(p + extensions) != bytes - extensions - 2) { return; }
    struct tls13_session *session = channel->session;
    uint64_t now = channel->session_now, expires = now + (lifetime > UTC_MAX_AGE ? UTC_MAX_AGE : lifetime);
    if (expires > session->valid_until) { expires = session->valid_until; }
    size_t digest = tls13_hash_size(channel->suite);
    if (expires <= now ||
        !tls13_suite_expand(
            channel->suite, channel->resumption_master, "resumption", p + 9, nonce_bytes, session->psk, digest)) {
        return;
    }
    session->ticket_bytes = (unsigned)ticket;
    session->issued = now;
    session->expires = expires;
    session->age_add = age_add;
    copy_bytes(session->ticket, p + at, ticket);
}

static bool skip_tickets(struct tls13_channel *channel, const unsigned char *data, size_t bytes)
{
    while (bytes) {
        if (channel->ticket_remaining) {
            size_t part = bytes < channel->ticket_remaining ? bytes : channel->ticket_remaining;
            if (channel->session && channel->ticket_used <= sizeof(channel->ticket_message) &&
                part <= sizeof(channel->ticket_message) - channel->ticket_used) {
                copy_bytes(channel->ticket_message + channel->ticket_used, data, part);
                channel->ticket_used += part;
            } else {
                channel->ticket_used = sizeof(channel->ticket_message) + 1;
            }
            channel->ticket_remaining -= part;
            data += part;
            bytes -= part;
            if (!channel->ticket_remaining && channel->session &&
                channel->ticket_used <= sizeof(channel->ticket_message)) {
                store_ticket(channel);
            }
            continue;
        }
        channel->ticket_header[channel->ticket_header_bytes++] = *data++;
        --bytes;
        if (channel->ticket_header_bytes == 4) {
            size_t length = message_bytes(channel->ticket_header) - 4;
            if (channel->ticket_header[0] != 4 || length < 13 || length > TLS13_TRANSCRIPT_MAX) { return false; }
            channel->ticket_remaining = length;
            channel->ticket_header_bytes = 0;
            channel->ticket_used = 0;
        }
    }
    return true;
}

int64_t tls13_read(struct tls13_channel *channel, void *out, size_t capacity)
{
    if (!channel || !channel->active || (!out && capacity)) { return -1; }
    if (!capacity || channel->peer_closed) { return 0; }
    unsigned char rec_buf[RECORD_HEADER + RECORD_MAX];
    unsigned char *large = channel->receive_buffer;
    struct record record = {.data = large ? large : rec_buf, .cap = large ? RECORD_LARGE_MAX : RECORD_MAX};
    unsigned char *pending = large ? large + RECORD_HEADER : channel->pending;
    unsigned skipped = 0;
    int64_t out_bytes = -1;
    while (channel->start == channel->end) {
        if (++skipped > RECORD_COUNT_MAX || receive(&channel->io, &record) != TLS13_CLIENT_OK ||
            !unprotect(&record, &channel->rx)) {
            goto done;
        }
        unsigned char *p = record.data + RECORD_HEADER;
        if (record.type == HANDSHAKE && skip_tickets(channel, p, record.size)) { continue; }
        if (channel->ticket_remaining || channel->ticket_header_bytes) { goto done; }
        if (record.type == ALERT && record.size == 2 && p[0] == 1 && !p[1]) {
            channel->peer_closed = true;
            out_bytes = 0;
            goto done;
        }
        if (record.type != APPLICATION || record.size > 16384) { goto done; }
        if (!large) { copy_bytes(pending, p, record.size); }
        channel->start = 0;
        channel->end = record.size;
    }
    size_t bytes = channel->end - channel->start;
    if (bytes > capacity) { bytes = capacity; }
    copy_bytes(out, pending + channel->start, bytes);
    channel->start += bytes;
    out_bytes = (int64_t)bytes;
done:
    crypto_wipe(rec_buf, sizeof(rec_buf));
    if (out_bytes < 0) {
        if (large) { crypto_wipe(large, TLS13_LARGE_RECORD_BYTES); }
        if (channel->session) { crypto_wipe(channel->session, sizeof(*channel->session)); }
        crypto_wipe(channel, sizeof(*channel));
    }
    return out_bytes;
}

void tls13_receive_buffer(struct tls13_channel *channel, unsigned char *buffer) { channel->receive_buffer = buffer; }

bool tls13_write(struct tls13_channel *channel, const void *data, size_t bytes)
{
    if (!channel || !channel->active || channel->peer_closed || (!data && bytes)) { return false; }
    unsigned char rec_buf[RECORD_HEADER + RECORD_MAX];
    struct record record = {.data = rec_buf, .cap = RECORD_MAX};
    const unsigned char *input = data;
    bool ok = true;
    while (bytes) {
        size_t part = bytes > 2048 ? 2048 : bytes;
        if (!send_protected(&channel->io, &record, &channel->tx, APPLICATION, input, part)) {
            ok = false;
            break;
        }
        input += part;
        bytes -= part;
    }
    crypto_wipe(rec_buf, sizeof(rec_buf));
    return ok;
}

bool tls13_close(struct tls13_channel *channel)
{
    if (!channel || !channel->active) { return false; }
    static const unsigned char close_notify[] = {1, 0};
    unsigned char rec_buf[RECORD_HEADER + RECORD_MAX];
    struct record record = {.data = rec_buf, .cap = RECORD_MAX};
    bool ok = send_protected(&channel->io, &record, &channel->tx, ALERT, close_notify, sizeof(close_notify));
    crypto_wipe(rec_buf, sizeof(rec_buf));
    if (channel->receive_buffer) { crypto_wipe(channel->receive_buffer, TLS13_LARGE_RECORD_BYTES); }
    crypto_wipe(channel, sizeof(*channel));
    return ok;
}
