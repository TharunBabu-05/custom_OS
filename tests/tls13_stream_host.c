#include "tls13_client.h"
#include "ecdsa.h"
#include "crypto.h"
#include "aes_gcm.h"
#include "sha384.h"
#include "tls13_keys.h"
#include "x25519.h"
#include "host_assert.h"
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool from_peer(void *context, void *data, size_t count)
{
    bool damage = *(bool *)context;
    if (fread(data, 1, count, stdin) != count) { return false; }
    if (damage && count > 16) { ((unsigned char *)data)[count - 1] ^= 1; }
    return true;
}
static bool to_peer(void *unused, const void *data, size_t count)
{
    (void)unused;
    return fwrite(data, 1, count, stdout) == count && !fflush(stdout);
}
static bool random_bytes(void *unused, void *data, size_t count)
{
    (void)unused;
    return BCryptGenRandom(NULL, data, (ULONG)count, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}
static bool sign_hash(void *key, const unsigned char hash[32], unsigned char der[72], size_t *bytes)
{
    unsigned char nonce[32];
    *bytes = 0;
    for (unsigned i = 0; i < 4 && !*bytes; ++i) {
        if (!random_bytes(NULL, nonce, sizeof(nonce))) { break; }
        *bytes = ecdsa_p256_sign(key, nonce, hash, der);
    }
    crypto_wipe(nonce, sizeof(nonce));
    return *bytes != 0;
}
static size_t load(const char *path, unsigned char *buffer, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    if (!file) { return 0; }
    size_t bytes = fread(buffer, 1, capacity, file);
    bool good = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return good ? bytes : 0;
}

static bool equals_hex(const unsigned char *value, size_t count, const char *hex)
{
    static const char alphabet[] = "0123456789abcdef";
    for (size_t i = 0; i < count; ++i) {
        if (hex[i * 2] != alphabet[value[i] >> 4] || hex[i * 2 + 1] != alphabet[value[i] & 15]) { return false; }
    }
    return !hex[count * 2];
}

static void vectors(void)
{
    static const unsigned char malformed[][8] = {
        {0x30, 0x84, 0x7f, 0xff, 0xff, 0xff, 0, 0}, {0x30, 0x80, 0x30, 0, 0, 0, 0, 0}, {0x30, 6, 0x30, 9, 0, 0, 0, 0}};
    for (unsigned i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        struct pinned_cert parsed;
        assert(pinned_cert_verify(malformed[i], sizeof(malformed[i]), "fixture.test", &parsed) == CERT_FORMAT);
    }
    puts("PASS: TLS certificate DER oversized, indefinite, and truncated lengths.");
    const unsigned char scalar[32] = {0x77, 0x07, 0x6d, 0x0a, 0x73, 0x18, 0xa5, 0x7d, 0x3c, 0x16, 0xc1,
                                      0x72, 0x51, 0xb2, 0x66, 0x45, 0xdf, 0x4c, 0x2f, 0x87, 0xeb, 0xc0,
                                      0x99, 0x2a, 0xb1, 0x77, 0xfb, 0xa5, 0x1d, 0xb9, 0x2c, 0x2a};
    unsigned char peer[32] = {0xde, 0x9e, 0xdb, 0x7d, 0x7b, 0x7d, 0xc1, 0xb4, 0xd3, 0x5b, 0x61,
                              0xc2, 0xec, 0xe4, 0x35, 0x37, 0x3f, 0x83, 0x43, 0xc8, 0x5b, 0x78,
                              0x67, 0x4d, 0xad, 0xfc, 0x7e, 0x14, 0x6f, 0x88, 0x2b, 0x4f};
    unsigned char digest[48], finished[48], input[256], point[32], base[32] = {9};
    const unsigned char zero[32] = {0}, nonce[12] = {0};
    assert(x25519(scalar, peer, point));
    assert(equals_hex(point, 32, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"));
    peer[31] |= 128;
    assert(x25519(scalar, peer, peer) && crypto_equal(point, peer, 32));
    assert(!x25519(scalar, zero, point) && crypto_equal(point, zero, 32));
    assert(x25519(scalar, base, point));
    assert(equals_hex(point, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
    memset(base, 0xff, sizeof(base));
    base[0] = 0xf6;
    base[31] = 0x7f; /* p + 9 */
    assert(x25519(scalar, base, base) && crypto_equal(point, base, 32));

    for (size_t i = 0; i < sizeof(input); ++i) { input[i] = (unsigned char)i; }
    struct sha384 hash;
    sha384_init(&hash);
    sha384_update(&hash, input, 111);
    sha384_update(&hash, input + 111, 145);
    sha384_final(&hash, digest);
    assert(equals_hex(
        digest, 48,
        "ffdaebff65ed05cf400f0221c4ccfb4b2104fb6a51f87e40be6c4309386bfdec2892e9179b34632331a59592737db5c5"));
    unsigned suite = TLS13_AES_256_GCM_SHA384;
    tls13_suite_hash(suite, "OurOS TLS fixture", 17, digest);
    struct tls13_key_schedule keys;
    assert(tls13_handshake_keys(suite, input, digest, &keys));
    assert(equals_hex(
        keys.client, 48,
        "ed0718acf06522b0e5aa96e568ba41f85865e41e723eb002ed2b1c2fe1bf1520dbc6d8e2573130fc8d7969f2181b2aee"));
    assert(equals_hex(
        keys.server, 48,
        "cb17e69df7002083372a9b8c89e9bf3a16e4b27735be65d74819c0414ae849ba05ce86457acf255699e6df52842f3d2d"));
    assert(equals_hex(
        keys.master, 48,
        "16d23b35c31232dd08cf8189bfb64942b4232e1b8787e94fa3fbf16413dc38ed5a7b3410e633a2cc9c790e22541ffae7"));
    assert(tls13_suite_finished(suite, keys.client, digest, finished));
    assert(equals_hex(
        finished, 48,
        "da5decf128cdee975afcaee511ae9b432247a1ee4bbe4a475ba24b42c8803d5b1cab46df8bf555aca36c1279330ad39f"));

    unsigned char block[16] = {0}, tag[16], copy[16];
    assert(aes_gcm_seal(zero, 32, nonce, NULL, 0, block, sizeof(block), tag));
    assert(equals_hex(block, 16, "cea7403d4d606b6e074ec5d3baf39d18"));
    assert(equals_hex(tag, 16, "d0d1c8a799996bf0265b98b5d48ab919"));
    memcpy(copy, block, sizeof(copy));
    tag[0] ^= 1;
    assert(!aes_gcm_open(zero, 32, nonce, NULL, 0, copy, sizeof(copy), tag) && crypto_equal(block, copy, 16));
    tag[0] ^= 1;
    assert(aes_gcm_open(zero, 32, nonce, NULL, 0, block, sizeof(block), tag) && crypto_equal(block, zero, 16));
    puts("PASS: X25519 shared secret and invalid peers, SHA-384, TLS HKDF, AES-256-GCM and tag rejection.");
}

static void rsa_vectors(const char *modulus_path, const char *pss_path, const char *v15_path)
{
    unsigned char modulus[RSA_MAX_BYTES], pss[RSA_MAX_BYTES], v15[RSA_MAX_BYTES], digest[32];
    size_t bytes = load(modulus_path, modulus, sizeof(modulus));
    assert(bytes == 256 && load(pss_path, pss, sizeof(pss)) == bytes && load(v15_path, v15, sizeof(v15)) == bytes);
    const struct rsa_public key = {modulus, bytes, 65537};
    tls13_hash("OurOS RSA fixture", 17, digest);
    assert(rsa_sha256_verify(&key, digest, pss, bytes, true));
    assert(rsa_sha256_verify(&key, digest, v15, bytes, false));
    assert(!rsa_sha256_verify(&key, digest, v15, bytes, true));
    assert(!rsa_sha256_verify(&key, digest, pss, bytes, false));
    assert(!rsa_sha256_verify(&key, digest, modulus, bytes, true));
    pss[0] ^= 1;
    assert(!rsa_sha256_verify(&key, digest, pss, bytes, true));
    puts("PASS: OpenSSL RSA-PSS and PKCS#1 signatures, wrong scheme and damaged signature rejection.");
}

struct client_offer {
    unsigned char record[4096];
    size_t bytes;
};
static bool fixture_read(void *context, void *data, size_t bytes)
{
    (void)context;
    (void)data;
    (void)bytes;
    return false;
}
static bool fixture_random(void *context, void *data, size_t bytes)
{
    (void)context;
    memset(data, 1, bytes);
    return true;
}
static bool capture_offer(void *context, const void *data, size_t bytes)
{
    struct client_offer *offer = context;
    if (bytes > sizeof(offer->record)) { return false; }
    offer->bytes = bytes;
    memcpy(offer->record, data, bytes);
    return true;
}
static unsigned read16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }

static bool offered_psk(const struct client_offer *offer)
{
    size_t at = 43;
    assert(offer->bytes > at);
    at += 1 + offer->record[at];
    at += 2 + read16(offer->record + at);
    at += 1 + offer->record[at];
    size_t end = at + 2 + read16(offer->record + at);
    at += 2;
    assert(end == offer->bytes);
    while (at < end) {
        unsigned type = read16(offer->record + at);
        at += 4 + read16(offer->record + at + 2);
        if (type == 41) { return at == end; }
    }
    return false;
}

static void session_vectors(void)
{
    const unsigned char data[] = {0x30}, other[] = {0x31}, identity[] = {0, 1, 0x30};
    const struct tls13_certificate anchor = {data, sizeof(data)}, different = {other, sizeof(other)};
    struct tls13_roots roots = {.anchors = &anchor, .count = 1, .now = 1800000000};
    const struct tls13_session baseline = {
        .ticket = {1, 2, 3},
        .ticket_bytes = 3,
        .psk = {4, 5, 6},
        .host = "fixture.test",
        .suite = TLS13_AES_128_GCM_SHA256,
        .port = 443,
        .http11 = true,
        .issued = 1799999999,
        .expires = 1800000002,
        .valid_until = 1800000010};
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        struct tls13_session cache = baseline;
        tls13_hash(identity, sizeof(identity), cache.trust_id);
        if (scenario == 1) { cache.expires = roots.now; }
        if (scenario == 2) { cache.host[0] = 'x'; }
        if (scenario == 3) {
            roots.anchors = &different;
        } else {
            roots.anchors = &anchor;
        }
        unsigned port = scenario == 4 ? 8443 : 443;
        struct client_offer offer = {0};
        const struct tls13_io transport = {&offer, fixture_read, capture_offer, fixture_random};
        struct tls13_channel channel;
        enum tls13_auth_result auth;
        assert(
            tls13_connect_http_cached(&channel, &transport, "fixture.test", port, &roots, &cache, &auth) ==
            TLS13_CLIENT_IO);
        assert(offered_psk(&offer) == (scenario == 0));
        assert(!cache.ticket_bytes);
    }
    puts("PASS: ticket offer is scoped to lifetime, hostname, trust anchors and port.");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "vectors")) {
        vectors();
        session_vectors();
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "rsa")) {
        rsa_vectors(argv[2], argv[3], argv[4]);
        return 0;
    }
    if (_setmode(_fileno(stdin), _O_BINARY) < 0 || _setmode(_fileno(stdout), _O_BINARY) < 0) { return 2; }
    bool damage = false;
    const struct tls13_io io = {&damage, from_peer, to_peer, random_bytes};
    struct tls13_channel channel;
    enum tls13_client_result result;
    unsigned char cert[PINNED_CERT_MAX], intermediate[PINNED_CERT_MAX];
    bool server = argc == 5 && !strcmp(argv[1], "server");
    enum tls13_auth_result auth = TLS13_AUTH_FORMAT;
    if (server) {
        struct tls13_certificate chain[] = {
            {cert, load(argv[2], cert, sizeof(cert))},
            {intermediate, load(argv[3], intermediate, sizeof(intermediate))}};
        unsigned char key[32];
        if (!chain[0].bytes || !chain[1].bytes || load(argv[4], key, sizeof(key)) != sizeof(key)) { return 2; }
        struct tls13_identity identity = {.chain = chain, .count = 2, .sign = sign_hash, .context = key};
        /* TLS13_CLIENT_CA=DER: require a client certificate from it (task 590). */
        static unsigned char client_ca[PINNED_CERT_MAX];
        struct tls13_certificate client_anchor;
        struct tls13_roots clients;
        const char *ca_path = getenv("TLS13_CLIENT_CA");
        if (ca_path) {
            client_anchor = (struct tls13_certificate){client_ca, load(ca_path, client_ca, sizeof(client_ca))};
            if (!client_anchor.bytes) { return 2; }
            clients = (struct tls13_roots){.anchors = &client_anchor, .count = 1, .now = (uint64_t)time(NULL)};
            identity.clients = &clients;
            identity.verify_client = tls13_authenticate_client;
        }
        result = tls13_accept_http(&channel, &io, &identity);
        crypto_wipe(key, sizeof(key));
        if (result == TLS13_CLIENT_OK && channel.peer_authenticated) {
            fprintf(stderr, "TLS client certificate=");
            for (unsigned i = 0; i < 32; ++i) { fprintf(stderr, "%02x", channel.peer_certificate[i]); }
            fprintf(stderr, "\n");
        }
    } else if (argc == 6 && !strcmp(argv[1], "client")) {
        struct tls13_certificate root = {cert, load(argv[2], cert, sizeof(cert))};
        if (!root.bytes) { return 2; }
        uint64_t now = !strcmp(argv[4], "now") ? (uint64_t)time(NULL) : strtoull(argv[4], NULL, 10);
        struct tls13_roots roots = {.anchors = &root, .count = 1, .now = now};
        /* TLS13_CLIENT_CERT=DER and TLS13_CLIENT_KEY=32-byte scalar: answer a
         * CertificateRequest with this identity (task 590). */
        static unsigned char client_cert[PINNED_CERT_MAX], client_key[32];
        struct tls13_certificate client_chain;
        struct tls13_identity client;
        const char *cert_path = getenv("TLS13_CLIENT_CERT"), *key_path = getenv("TLS13_CLIENT_KEY");
        if (cert_path && key_path) {
            client_chain = (struct tls13_certificate){client_cert, load(cert_path, client_cert, sizeof(client_cert))};
            if (!client_chain.bytes || load(key_path, client_key, sizeof(client_key)) != sizeof(client_key)) {
                return 2;
            }
            client =
                (struct tls13_identity){.chain = &client_chain, .count = 1, .sign = sign_hash, .context = client_key};
            roots.identity = &client;
        }
        result = tls13_connect_http(&channel, &io, argv[3], NULL, NULL, &roots, &auth);
    } else {
        return 2;
    }
    if (result != TLS13_CLIENT_OK) {
        fprintf(stderr, "TLS handshake result=%u auth=%u\n", (unsigned)result, (unsigned)auth);
        return 3;
    }
    fprintf(
        stderr, "TLS negotiated suite=%04x group=%u signature=%04x\n", channel.suite, channel.group,
        channel.signature_scheme);
    fprintf(stderr, "ALPN=%s\n", channel.http11 ? "http/1.1" : "none");
    static const char request[] = "interop TLS check";
    char reply[sizeof(request)];
    size_t offset = 0;
    if (!server && !tls13_write(&channel, request, sizeof(request))) { return 4; }
    damage = !server && !strcmp(argv[5], "damage");
    while (offset < sizeof(reply)) {
        int64_t n = tls13_read(&channel, reply + offset, sizeof(reply) - offset);
        if (n <= 0) { return 5; }
        offset += (size_t)n;
    }
    if (memcmp(reply, request, sizeof(request)) || (server && !tls13_write(&channel, reply, sizeof(reply)))) {
        return 6;
    }
    return tls13_close(&channel) ? 0 : 7;
}
