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

#define NTP_UNIX_EPOCH 2208988800ULL /* seconds from 1900 to 1970 */
#define NTP_NS_PER_S 1000000000ULL
uint64_t ntp_stamp_from_ns(int64_t unix_ns)
{
    uint64_t seconds = (uint64_t)unix_ns / NTP_NS_PER_S + NTP_UNIX_EPOCH, ns = (uint64_t)unix_ns % NTP_NS_PER_S;
    return (seconds << 32) | ((ns << 32) / NTP_NS_PER_S);
}
int64_t ntp_stamp_to_ns(uint64_t stamp)
{
    uint64_t seconds = stamp >> 32, fraction = stamp & 0xffffffffu;
    if (seconds < 3155673600ULL) { seconds += 1ULL << 32; }
    return (int64_t)((seconds - NTP_UNIX_EPOCH) * NTP_NS_PER_S + ((fraction * NTP_NS_PER_S) >> 32));
}
void ntp_put_stamp(uint8_t *at, uint64_t stamp)
{
    net_put32(at, (uint32_t)(stamp >> 32));
    net_put32(at + 4, (uint32_t)stamp);
}
static uint64_t stamp_at(const uint8_t *p) { return (uint64_t)net_be32(p) << 32 | net_be32(p + 4); }
void ntp_request(uint8_t packet[SNTP_PACKET_BYTES], uint64_t origin)
{
    for (unsigned i = 0; i < SNTP_PACKET_BYTES; ++i) { packet[i] = 0; }
    packet[0] = 0x23;
    ntp_put_stamp(packet + 40, origin);
}
/* Server mode, version 4, synchronized stratum 1-15, our origin echoed,
 * both server stamps present, root delay at most two seconds. */
static bool server_reply(const uint8_t *p, size_t bytes, const uint8_t origin[8])
{
    return p && bytes == SNTP_PACKET_BYTES && (p[0] >> 6) != 3 && (p[0] & 7) == 4 && ((p[0] >> 3) & 7) == 4 && p[1] &&
        p[1] <= 15 && (net_be32(origin) || net_be32(origin + 4)) && net_equal(p + 24, origin, 8) &&
        (net_be32(p + 32) || net_be32(p + 36)) && (net_be32(p + 40) || net_be32(p + 44)) &&
        net_be32(p + 8) <= 2 * 65536u;
}
bool ntp_reply_times(const void *data, size_t bytes, uint64_t origin, int64_t *receive_ns, int64_t *transmit_ns)
{
    uint8_t echo[8];
    ntp_put_stamp(echo, origin);
    const uint8_t *p = data;
    if (!receive_ns || !transmit_ns || !server_reply(p, bytes, echo)) { return false; }
    int64_t rx = ntp_stamp_to_ns(stamp_at(p + 32)), tx = ntp_stamp_to_ns(stamp_at(p + 40));
    if (tx < 946684800LL * (int64_t)NTP_NS_PER_S || tx >= 4102444800LL * (int64_t)NTP_NS_PER_S || tx < rx ||
        tx - rx > 5 * (int64_t)NTP_NS_PER_S) {
        return false;
    }
    *receive_ns = rx;
    *transmit_ns = tx;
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
    if (!nonce || !unix_seconds || !server_reply(p, bytes, nonce)) { return false; }
    uint64_t rx = seconds(p + 32), tx = seconds(p + 40);
    if (tx < 946684800ULL || tx >= 4102444800ULL || tx < rx || tx - rx > 5 ||
        (tx == rx && net_be32(p + 44) < net_be32(p + 36))) {
        return false;
    }
    *unix_seconds = tx;
    return true;
}
