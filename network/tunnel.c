
#include "tunnel.h"
#include "net_wire.h"
#include <string.h>

enum { PACKETS = 8 };
struct packet {
    uint8_t data[UOS_TUN_MTU];
    size_t bytes;
};
struct ring {
    struct packet rows[PACKETS];
    unsigned head, count;
};
static struct tunnel {
    uint64_t owner;
    struct uos_tun_config config;
    struct ring output, input;
} tun;

static bool present(const uint8_t *p, unsigned n)
{
    uint8_t value = 0;
    for (unsigned i = 0; i < n; ++i) { value |= p[i]; }
    return value != 0;
}
bool tunnel_packet(const void *packet, size_t bytes)
{
    const uint8_t *ip = packet;
    if (bytes < 20 || bytes > UOS_TUN_MTU) { return false; }
    if (ip[0] == 0x45) {
        return net_be16(ip + 2) == bytes && ip[8] && !(net_be16(ip + 6) & 0xbfff) && !net_checksum(ip, 20, 0) &&
            ip[12] && ip[12] < 224 && ip[12] != 127 && ip[16] && ip[16] < 224 && ip[16] != 127;
    }
    return (ip[0] >> 4) == 6 && bytes >= 40 && net_be16(ip + 4) == bytes - 40 && ip[7] && ip[8] != 0xff &&
        ip[24] != 0xff && present(ip + 8, 16) && present(ip + 24, 16);
}
bool tunnel_route(const void *packet, size_t bytes)
{
    const uint8_t *ip = packet;
    if (!tun.owner || bytes < 20) { return false; }
    if ((ip[0] >> 4) == 4) {
        if (ip[0] == 0x45 && bytes >= 28 && ip[9] == 17 && net_be16(ip + 20) == tun.config.carrier &&
            net_be16(ip + 22) == tun.config.carrier) {
            return false;
        }
        return tunnel_peer4(ip + 16);
    }
    return (ip[0] >> 4) == 6 && bytes >= 40 && tunnel_peer6(ip + 24);
}
bool tunnel_peer4(const uint8_t address[4])
{ return tun.owner && present(address, 4) && net_equal(address, tun.config.peer4, 4); }
bool tunnel_peer6(const uint8_t address[16])
{ return tun.owner && present(address, 16) && net_equal(address, tun.config.peer6, 16); }
bool tunnel_get_peer6(uint8_t address[16])
{
    if (!tun.owner || !present(tun.config.peer6, 16)) { return false; }
    memcpy(address, tun.config.peer6, 16);
    return true;
}
bool tunnel_forwarding(void) { return tun.owner && (tun.config.flags & UOS_TUN_FORWARD); }
enum fs_result tunnel_control(uint64_t owner, unsigned request, const void *arg, size_t bytes)
{
    if (request == UOS_IOCTL_TUN_DETACH && !bytes && tun.owner == owner) {
        tunnel_release(owner);
        return FS_OK;
    }
    if (request != UOS_IOCTL_TUN_ATTACH || bytes != sizeof(struct uos_tun_config)) { return FS_BAD_ARGUMENT; }
    if (tun.owner) { return FS_BUSY; }
    const struct uos_tun_config *config = arg;
    if (!owner || config->reserved || config->carrier < 1024 || (config->flags & ~UOS_TUN_FORWARD) ||
        (!present(config->peer4, 4) && !present(config->peer6, 16)) || config->peer4[0] >= 224 ||
        config->peer4[0] == 127 || config->peer6[0] == 0xff || (present(config->peer4, 4) && !config->peer4[0])) {
        return FS_BAD_ARGUMENT;
    }
    tun.owner = owner;
    tun.config = *config;
    return FS_OK;
}
void tunnel_release(uint64_t owner)
{
    if (owner && tun.owner == owner) { memset(&tun, 0, sizeof(tun)); }
}
static enum fs_result enqueue(struct ring *ring, const void *data, size_t n)
{
    if (ring->count == PACKETS) { return FS_AGAIN; }
    struct packet *p = &ring->rows[(ring->head + ring->count) % PACKETS];
    memcpy(p->data, data, n);
    p->bytes = n;
    ++ring->count;
    return FS_OK;
}
static void consume(struct ring *ring)
{
    if (ring->count) {
        ring->head = (ring->head + 1) % PACKETS;
        --ring->count;
    }
}
enum fs_result tunnel_output(const void *data, size_t n)
{ return tunnel_route(data, n) && tunnel_packet(data, n) ? enqueue(&tun.output, data, n) : FS_BAD_ARGUMENT; }
const uint8_t *tunnel_input(size_t *length)
{
    if (!tun.input.count) { return NULL; }
    const struct packet *p = &tun.input.rows[tun.input.head];
    *length = p->bytes;
    return p->data;
}
void tunnel_input_done(void) { consume(&tun.input); }
enum fs_result tunnel_read(uint64_t owner, void *out, size_t capacity, size_t *n)
{
    if (!tun.owner || tun.owner != owner) { return FS_ACCESS; }
    if (!tun.output.count) { return FS_AGAIN; }
    const struct packet *p = &tun.output.rows[tun.output.head];
    if (p->bytes > capacity) { return FS_BAD_ARGUMENT; }
    memcpy(out, p->data, p->bytes);
    *n = p->bytes;
    consume(&tun.output);
    return FS_OK;
}
enum fs_result tunnel_write(uint64_t owner, const void *data, size_t bytes, size_t *n)
{
    if (!tun.owner || tun.owner != owner) { return FS_ACCESS; }
    if (!tunnel_packet(data, bytes)) { return FS_BAD_ARGUMENT; }
    const uint8_t *ip = data;
    if (ip[0] == 0x45 ? !net_equal(ip + 12, tun.config.peer4, 4)
                      : (!(tun.config.flags & UOS_TUN_FORWARD) && !net_equal(ip + 8, tun.config.peer6, 16))) {
        return FS_ACCESS;
    }
    enum fs_result result = enqueue(&tun.input, data, bytes);
    if (result == FS_OK) { *n = bytes; }
    return result;
}
unsigned tunnel_ready(uint64_t owner)
{
    if (!tun.owner || tun.owner != owner) { return 0; }
    return (tun.output.count ? UOS_EVENT_READ : 0) | (tun.input.count < PACKETS ? UOS_EVENT_WRITE : 0);
}
