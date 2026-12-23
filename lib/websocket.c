#include "websocket.h"
#include <string.h>

static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint32_t rotate(uint32_t value, unsigned shift) { return (value << shift) | (value >> (32 - shift)); }

static void sha1_block(uint32_t state[5], const unsigned char *block)
{
    uint32_t w[80], a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned char *p = block + 4 * i;
        w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    }
    for (unsigned i = 16; i < 80; ++i) { w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1); }
    static const uint32_t constants[4] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
    for (unsigned i = 0; i < 80; ++i) {
        unsigned phase = i / 20;
        uint32_t f = phase == 0 ? (b & c) | (~b & d) : phase == 2 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
        uint32_t next = rotate(a, 5) + f + e + constants[phase] + w[i];
        e = d;
        d = c;
        c = rotate(b, 30);
        b = a;
        a = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

bool websocket_accept_key(const char *key, char out[29])
{
    if (strlen(key) != 24 || key[22] != '=' || key[23] != '=') { return false; }
    for (unsigned i = 0; i < 22; ++i) {
        const char *entry = strchr(base64, key[i]);
        if (!entry || (i == 21 && ((entry - base64) & 15))) { return false; }
    }
    /* The padded 24-byte key and 36-byte RFC GUID always take two SHA-1 blocks. */
    unsigned char blocks[128] = {0}, digest[20];
    uint32_t hash[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    memcpy(blocks, key, 24);
    memcpy(blocks + 24, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
    blocks[60] = 0x80;
    blocks[126] = 1;
    blocks[127] = 0xe0;
    sha1_block(hash, blocks);
    sha1_block(hash, blocks + 64);
    for (unsigned i = 0; i < 20; ++i) { digest[i] = (unsigned char)(hash[i / 4] >> (24 - 8 * (i % 4))); }
    for (unsigned i = 0, j = 0; i < 20; i += 3, j += 4) {
        unsigned a = digest[i], b = digest[i + 1], c = i + 2 < 20 ? digest[i + 2] : 0;
        out[j] = base64[a >> 2];
        out[j + 1] = base64[((a & 3) << 4) | (b >> 4)];
        out[j + 2] = base64[((b & 15) << 2) | (c >> 6)];
        out[j + 3] = i + 2 < 20 ? base64[c & 63] : '=';
    }
    out[28] = 0;
    return true;
}

bool websocket_upgrade(struct http1_io *io, const struct http1_message *request)
{
    char accept[29];
    const char reply[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                         "Connection: Upgrade\r\nSec-WebSocket-Accept: ";
    return request->websocket && websocket_accept_key(request->websocket_key, accept) &&
        io->write(io->context, reply, sizeof(reply) - 1) && io->write(io->context, accept, 28) &&
        io->write(io->context, "\r\n\r\n", 4);
}

bool websocket_send(struct http1_io *io, unsigned op, const void *data, size_t bytes)
{
    if ((op != 1 && op != 2 && op != 8 && op != 9 && op != 10) || bytes > (op >= 8 ? 125u : 65535u) ||
        (bytes && !data)) {
        return false;
    }
    unsigned char h[4] = {(unsigned char)(0x80 | op), (unsigned char)bytes, 0, 0};
    size_t len = 2;
    if (bytes > 125) {
        h[1] = 126;
        h[2] = (unsigned char)(bytes >> 8);
        h[3] = (unsigned char)bytes;
        len = 4;
    }
    return io->write(io->context, h, len) && (!bytes || io->write(io->context, data, bytes));
}

static int reject(struct http1_io *io, unsigned code)
{
    unsigned char payload[2] = {(unsigned char)(code >> 8), (unsigned char)code};
    (void)websocket_send(io, 8, payload, sizeof(payload));
    return -1;
}

static bool utf8(const unsigned char *data, size_t bytes)
{
    while (bytes) {
        unsigned first = *data++;
        --bytes;
        if (first < 128) { continue; }
        if (first < 0xc2 || first > 0xf4) { return false; }
        unsigned n = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (n > bytes) { return false; }
        unsigned low = first == 0xe0 ? 0xa0 : first == 0xf0 ? 0x90 : 0x80;
        unsigned high = first == 0xed ? 0x9f : first == 0xf4 ? 0x8f : 0xbf;
        if (data[0] < low || data[0] > high) { return false; }
        for (unsigned i = 1; i < n; ++i) {
            if ((data[i] & 0xc0) != 0x80) { return false; }
        }
        data += n;
        bytes -= n;
    }
    return true;
}

int websocket_control(struct http1_io *io)
{
    unsigned char h[2], mask[4], data[125];
    if (!http1_read_exact(io, h, sizeof(h))) { return 0; }
    unsigned op = h[0] & 15, b = h[1] & 127;
    if ((h[0] & 0x70) || !(h[1] & 128)) { return reject(io, 1002); }
    if (op == 0 || op == 1 || op == 2) { return reject(io, 1003); }
    if (!(h[0] & 128) || b > 125 || (op != 8 && op != 9 && op != 10) || (op == 8 && b == 1)) {
        return reject(io, 1002);
    }
    if (!http1_read_exact(io, mask, sizeof(mask)) || !http1_read_exact(io, data, b)) { return -1; }
    for (unsigned i = 0; i < b; ++i) { data[i] ^= mask[i & 3]; }
    if (op == 8) {
        if (b) {
            unsigned code = (unsigned)data[0] * 256 + data[1];
            if (code < 1000 || code >= 5000 || code == 1004 || code == 1005 || code == 1006 ||
                (code >= 1015 && code < 3000)) {
                return reject(io, 1002);
            }
            if (!utf8(data + 2, b - 2)) { return reject(io, 1007); }
            /* Respond with the close code. The dashboard does not consume a reason string. */
            b = 2;
        }
        return websocket_send(io, 8, data, b) ? 0 : -1;
    }
    return op == 10 || websocket_send(io, 10, data, b) ? 1 : -1;
}
static void websocket_client_key(const unsigned char nonce[16], char out[25])
{
    unsigned at = 0;
    for (unsigned i = 0; i < 16; i += 3) {
        unsigned a = nonce[i], b = i + 1 < 16 ? nonce[i + 1] : 0, c = i + 2 < 16 ? nonce[i + 2] : 0;
        out[at++] = base64[a >> 2];
        out[at++] = base64[(a & 3) * 16 + (b >> 4)];
        out[at++] = i + 1 < 16 ? base64[(b & 15) * 4 + (c >> 6)] : '=';
        out[at++] = i + 2 < 16 ? base64[c & 63] : '=';
    }
    out[at] = 0;
}

bool websocket_client_connect(struct http1_io *io, const char *host, const char *path, const unsigned char nonce[16])
{
    char key[25], expected[29];
    websocket_client_key(nonce, key);
    struct http1_message reply;
    return websocket_accept_key(key, expected) && http1_websocket_request(io, host, path, key) &&
        http1_headers(io, &reply, false) == 1 && reply.websocket &&
        !memcmp(reply.websocket_key, expected, sizeof(expected));
}

bool websocket_send_masked(
    struct http1_io *io, unsigned opcode, const void *data, size_t bytes, const unsigned char mask[4])
{
    if ((opcode != 1 && opcode != 8 && opcode != 10) || bytes > 125 || (bytes && !data)) { return false; }
    unsigned char packet[131] = {(unsigned char)(128 | opcode), (unsigned char)(128 | bytes)};
    memcpy(packet + 2, mask, 4);
    const unsigned char *text = data;
    for (size_t i = 0; i < bytes; ++i) { packet[6 + i] = text[i] ^ mask[i % 4]; }
    return io->write(io->context, packet, 6 + bytes);
}

int websocket_frame(struct http1_io *io, bool masked, unsigned *opcode, void *buffer, size_t capacity, size_t *bytes)
{
    unsigned char header[2], mask[4] = {0}, length[2];
    if (!http1_read_exact(io, header, sizeof(header))) { return 0; }
    unsigned op = header[0] & 15;
    size_t count = header[1] & 127;
    if ((header[0] & 0xf0) != 128 || !!(header[1] & 128) != masked || (op != 1 && op != 8 && op != 9 && op != 10) ||
        (op >= 8 && count > 125) || count == 127) {
        return -1;
    }
    if (count == 126) {
        if (!http1_read_exact(io, length, sizeof(length))) { return -1; }
        count = (size_t)length[0] * 256 + length[1];
        if (count < 126) { return -1; }
    }
    if (count > capacity || (masked && !http1_read_exact(io, mask, sizeof(mask))) ||
        !http1_read_exact(io, buffer, count)) {
        return -1;
    }
    unsigned char *payload = buffer;
    if (masked) {
        for (size_t i = 0; i < count; ++i) { payload[i] ^= mask[i % 4]; }
    }
    if (op == 1 && !utf8(payload, count)) { return -1; }
    *opcode = op;
    *bytes = count;
    return 1;
}
