#include "sntp.h"
#include "net_wire.h"

bool sntp_request(uint8_t packet[SNTP_PACKET_BYTES], const uint8_t nonce[8])
{
    if (!packet || !nonce || (!net_be32(nonce) && !net_be32(nonce + 4))) { return false; }
    for (unsigned i = 0; i < SNTP_PACKET_BYTES; ++i) { packet[i] = 0; }
    packet[0] = 0x23;
    for (unsigned i = 0; i < 8; ++i) { packet[40 + i] = nonce[i]; }
    return true;
}

static uint64_t seconds(const uint8_t *p)
{
    uint64_t stamp = net_be32(p);
    if (stamp < 3155673600ULL) { stamp += 1ULL << 32; }
    return stamp - 2208988800ULL;
}

bool sntp_reply(const void *data, size_t bytes, const uint8_t nonce[8], uint64_t *unix_seconds)
{
    const uint8_t *p = data;
    if (!p || bytes != SNTP_PACKET_BYTES || !nonce || !unix_seconds || (p[0] >> 6) == 3 || (p[0] & 7) != 4 ||
        ((p[0] >> 3) & 7) != 4 || !p[1] || p[1] > 15 || (!net_be32(nonce) && !net_be32(nonce + 4)) ||
        !net_equal(p + 24, nonce, 8) || (!net_be32(p + 32) && !net_be32(p + 36)) ||
        (!net_be32(p + 40) && !net_be32(p + 44))) {
        return false;
    }
    uint64_t rx = seconds(p + 32), tx = seconds(p + 40);
    if (tx < 946684800ULL || tx >= 4102444800ULL || tx < rx || tx - rx > 5 ||
        (tx == rx && net_be32(p + 44) < net_be32(p + 36)) || net_be32(p + 8) > 2 * 65536u) {
        return false;
    }
    *unix_seconds = tx;
    return true;
}
