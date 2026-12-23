#include "host_assert.h"
#include "ssh2.h"
#include "crypto.h"
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <bcrypt.h>
#include <string.h>

static bool read_wire(void *context, void *out, size_t bytes)
{
    (void)context;
    return fread(out, 1, bytes, stdin) == bytes;
}
static bool disconnected(void *context, void *out, size_t bytes)
{
    (void)context;
    (void)out;
    (void)bytes;
    return false;
}
static bool write_wire(void *context, const void *in, size_t bytes)
{
    const struct ssh_peer *peer = context;
    if (getenv("OUROS_SSH_BREAK_REKEY") && peer->exchanges && peer->tx_bytes >= peer->rekey_after) { return false; }
    return fwrite(in, 1, bytes, stdout) == bytes && !fflush(stdout);
}
static bool random_wire(void *context, void *out, size_t bytes)
{
    (void)context;
    return BCryptGenRandom(NULL, out, (ULONG)bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}
static bool read_key(const char *path, uint8_t *key, size_t bytes)
{
    FILE *file = fopen(path, "rb");
    if (!file) { return false; }
    bool ok = fread(key, 1, bytes, file) == bytes && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return ok;
}

static bool channel_packet(struct ssh_peer *peer, uint8_t type, uint32_t recipient, const void *data, size_t size)
{
    uint8_t bytes[SSH_APPLICATION_MAX + 32];
    struct ssh_message msg = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&msg, type);
    ssh_push_uint(&msg, recipient);
    if (type == 94) { ssh_push_string(&msg, data, size); }
    if (type == 93) { ssh_push_uint(&msg, (uint32_t)size); }
    if (type == 98) {
        ssh_push_text(&msg, "exit-status");
        ssh_push_byte(&msg, 0);
        ssh_push_uint(&msg, 7);
    }
    return ssh_send(peer, &msg);
}

static void server(struct ssh_peer *peer)
{
    struct ssh_fields in;
    assert(ssh_receive(peer, &in) && ssh_byte(&in) == 90 && ssh_equal(ssh_string(&in), "session"));
    uint32_t recipient = ssh_uint(&in), window = ssh_uint(&in), maximum = ssh_uint(&in);
    assert(ssh_end(&in) && maximum >= SSH_APPLICATION_MAX);
    uint8_t bytes[32];
    struct ssh_message msg = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&msg, 91);
    ssh_push_uint(&msg, recipient);
    ssh_push_uint(&msg, 0);
    ssh_push_uint(&msg, SSH_APPLICATION_MAX);
    ssh_push_uint(&msg, SSH_APPLICATION_MAX);
    assert(ssh_send(peer, &msg));
    for (;;) {
        assert(ssh_receive(peer, &in));
        unsigned type = ssh_byte(&in);
        assert(ssh_uint(&in) == 0 && !in.bad);
        if (type == 98) {
            bool exec = ssh_equal(ssh_string(&in), "exec");
            bool reply = ssh_byte(&in) != 0;
            if (reply) { assert(channel_packet(peer, exec ? 99 : 100, recipient, NULL, 0)); }
        } else if (type == 93) {
            uint32_t extra = ssh_uint(&in);
            assert(ssh_end(&in) && extra <= UINT32_MAX - window);
            window += extra;
        } else if (type == 94) {
            struct ssh_fields data = ssh_string(&in);
            assert(ssh_end(&in) && data.n <= SSH_APPLICATION_MAX && data.n <= window);
            assert(channel_packet(peer, 94, recipient, data.p, data.n));
            assert(channel_packet(peer, 93, recipient, NULL, data.n));
            window -= (uint32_t)data.n;
        } else {
            assert(type == 96 && ssh_end(&in));
            assert(channel_packet(peer, 98, recipient, NULL, 0));
            assert(channel_packet(peer, 96, recipient, NULL, 0));
            assert(channel_packet(peer, 97, recipient, NULL, 0));
            assert(ssh_receive(peer, &in) && ssh_byte(&in) == 97 && ssh_uint(&in) == 0 && ssh_end(&in));
            break;
        }
    }
}

static void client(
    struct ssh_peer *peer, const char *user, const uint8_t server_key[64], const uint8_t secret[32], bool terminal,
    bool interrupt_rekey)
{
    assert(ssh_handshake(peer, false, server_key));
    assert(ssh_authenticate(peer, false, user, secret));
    uint8_t bytes[128];
    struct ssh_fields in;
    struct ssh_message msg = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&msg, 90);
    ssh_push_text(&msg, "session");
    ssh_push_uint(&msg, 0);
    ssh_push_uint(&msg, 4096);
    ssh_push_uint(&msg, 4096);
    assert(ssh_send(peer, &msg) && ssh_receive(peer, &in) && ssh_byte(&in) == 91 && ssh_uint(&in) == 0);
    uint32_t remote = ssh_uint(&in);
    (void)ssh_uint(&in);
    (void)ssh_uint(&in);
    assert(ssh_end(&in));
    if (terminal) {
        msg.n = 0;
        ssh_push_byte(&msg, 98);
        ssh_push_uint(&msg, remote);
        ssh_push_text(&msg, "pty-req");
        ssh_push_byte(&msg, 1);
        ssh_push_text(&msg, "xterm");
        ssh_push_uint(&msg, 80);
        ssh_push_uint(&msg, 24);
        ssh_push_uint(&msg, 0);
        ssh_push_uint(&msg, 0);
        ssh_push_string(&msg, "\0", 1);
        assert(ssh_send(peer, &msg) && ssh_receive(peer, &in) && ssh_byte(&in) == 99 && !ssh_uint(&in) && ssh_end(&in));
    }
    if (interrupt_rekey) {
        peer->rekey_after = 1;
        peer->io.read = disconnected;
        assert(!channel_packet(peer, 96, remote, NULL, 0) && peer->failed && !peer->tx.active && !peer->rx.active);
        return;
    }
    msg.n = 0;
    ssh_push_byte(&msg, 98);
    ssh_push_uint(&msg, remote);
    ssh_push_text(&msg, "exec");
    ssh_push_byte(&msg, 1);
    ssh_push_text(&msg, terminal ? "/boot/CAT.ELF && /boot/LOGIN.ELF" : "printf stock-openssh; exit 7");
    assert(ssh_send(peer, &msg));
    if (terminal) {
        assert(ssh_receive(peer, &in) && ssh_byte(&in) == 99 && !ssh_uint(&in) && ssh_end(&in));
        msg.n = 0;
        ssh_push_byte(&msg, 98);
        ssh_push_uint(&msg, remote);
        ssh_push_text(&msg, "window-change");
        ssh_push_byte(&msg, 1);
        ssh_push_uint(&msg, 100);
        ssh_push_uint(&msg, 35);
        ssh_push_uint(&msg, 0);
        ssh_push_uint(&msg, 0);
        assert(ssh_send(peer, &msg) && ssh_receive(peer, &in) && ssh_byte(&in) == 99 && !ssh_uint(&in) && ssh_end(&in));
    }
    assert(channel_packet(peer, 96, remote, NULL, 0));
    bool output = false, exit_ok = false;
    char terminal_output[128] = {0};
    size_t used = 0;
    for (;;) {
        assert(ssh_receive(peer, &in));
        unsigned type = ssh_byte(&in);
        assert(ssh_uint(&in) == 0 && !in.bad);
        if (type == 94) {
            struct ssh_fields payload = ssh_string(&in);
            assert(ssh_end(&in));
            if (terminal) {
                assert(payload.n < sizeof(terminal_output) - used);
                memcpy(terminal_output + used, payload.p, payload.n);
                used += payload.n;
            } else {
                assert(ssh_equal(payload, "stock-openssh"));
                output = true;
            }
        } else if (type == 98) {
            assert(
                ssh_equal(ssh_string(&in), "exit-status") && !ssh_byte(&in) && ssh_uint(&in) == (terminal ? 0u : 7u) &&
                ssh_end(&in));
            exit_ok = true;
        } else if (type == 97) {
            assert(ssh_end(&in) && channel_packet(peer, 97, remote, NULL, 0));
            break;
        }
    }
    assert(exit_ok && (terminal ? strstr(terminal_output, "uid=1001 gid=1002 capabilities=15") != NULL : output));
}

/* Fixed regression inputs for the SSH length-prefixed field decoder. */
static void parser_vectors(void)
{
    static const uint8_t oversized[] = {0xff, 0xff, 0xff, 0xff, 0};
    static const uint8_t short_string[] = {0, 0, 0, 2, 'x'};
    static const uint8_t empty[] = {0, 0, 0, 0};
    struct ssh_fields a = {oversized, sizeof(oversized), false}, b = {short_string, sizeof(short_string), false};
    struct ssh_fields c = {empty, sizeof(empty), false};
    (void)ssh_string(&a);
    (void)ssh_string(&b);
    struct ssh_fields field = ssh_string(&c);
    assert(!ssh_end(&a) && !ssh_end(&b) && ssh_end(&c) && ssh_end(&field));
    puts("PASS: SSH oversized length, truncated string, and empty field.");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "vectors")) {
        parser_vectors();
        return 0;
    }
    if ((argc < 3 || argc > 5) || _setmode(_fileno(stdin), _O_BINARY) < 0 || _setmode(_fileno(stdout), _O_BINARY) < 0) {
        return 2;
    }
    uint8_t identity[32], credential[64];
    assert(read_key(argv[1], identity, sizeof(identity)) && read_key(argv[2], credential, sizeof(credential)));
    struct ssh_peer peer = {.io = {&peer, read_wire, write_wire, random_wire}};
    if (getenv("OUROS_SSH_REKEY")) { peer.rekey_after = 16384; }
    if (argc == 4 && getenv("OUROS_SSH_CHANGED_HOST")) {
        credential[0] ^= 1;
        assert(!ssh_handshake(&peer, false, credential) && !peer.tx.active && !peer.rx.active);
    } else if (argc >= 4) {
        client(&peer, argv[3], credential, identity, argc == 5, argc == 5 && !strcmp(argv[4], "interrupt"));
    } else {
        assert(ssh_handshake(&peer, true, identity));
        assert(ssh_authenticate(&peer, true, "fixture", credential));
        server(&peer);
    }
    fprintf(stderr, "SSH exchanges=%u\n", peer.exchanges);
    crypto_wipe(identity, sizeof(identity));
    crypto_wipe(&peer, sizeof(peer));
    return 0;
}
