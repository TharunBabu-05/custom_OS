/* faultchk: keep working while the kernel injects faults (task 620).
 *   faultchk files COUNT          write, read back and remove /data files
 *   faultchk udp IPv4 PORT COUNT  echo datagrams through a UDP server
 *   faultchk udpflood IPv4 PORT COUNT  send without waiting, check echoes
 *   faultchk tcp IPv4 PORT BYTES  echo a stream through a TCP server
 * An injected fault may make an operation fail with an error; that is
 * counted. Data that comes back different from what was written is a
 * failure (exit 1): a fault must never corrupt silently. */
#include "tcp_io.h"

static void number(uint64_t value)
{
    char text[20];
    unsigned i = sizeof(text);
    do {
        text[--i] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    uos_write(text + i, sizeof(text) - i);
}
static void field(const char *name, uint64_t value)
{
    uos_puts(" ");
    uos_puts(name);
    uos_puts("=");
    number(value);
}
static bool parse(const char *text, uint64_t *out)
{
    uint64_t v = 0;
    if (!*text) { return false; }
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || v > 100000000) { return false; }
        v = v * 10 + (uint64_t)(*text - '0');
    }
    *out = v;
    return true;
}
static bool ipv4(const char *text, uint8_t out[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned v = 0, digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 3) {
            v = v * 10 + (unsigned)(*text++ - '0');
            ++digits;
        }
        if (!digits || v > 255 || (i < 3 ? *text++ != '.' : *text)) { return false; }
        out[i] = (uint8_t)v;
    }
    return true;
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static uint8_t pattern(uint64_t seed, unsigned i) { return (uint8_t)((seed * 131 + i * 7 + (i >> 8)) ^ (seed >> 3)); }

static unsigned char buffer[2048], back[2048];

static int files(uint64_t count)
{
    uint64_t ok = 0, write_errors = 0, read_errors = 0, corrupt = 0;
    int64_t last_error = 0;
    char path[] = "/data/faultchk-0";
    for (uint64_t i = 0; i < count; ++i) {
        path[sizeof(path) - 2] = (char)('0' + i % 4);
        for (unsigned j = 0; j < sizeof(buffer); ++j) { buffer[j] = pattern(i, j); }
        int64_t fd = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
        bool written = fd >= 0 && uos_write_file((uint64_t)fd, buffer, sizeof(buffer)) == (int64_t)sizeof(buffer);
        if (fd >= 0 && uos_close((uint64_t)fd)) { written = false; }
        if (!written) {
            ++write_errors;
            (void)uos_remove(path, false);
            continue;
        }
        fd = uos_open(path, UOS_READ);
        /* Reads return at most 512 bytes at a time. */
        int64_t got = fd >= 0 ? 0 : fd;
        while (got >= 0 && got < (int64_t)sizeof(back)) {
            int64_t n = uos_read((uint64_t)fd, back + got, 512); /* larger reads are refused */
            if (n <= 0) {
                got = n < 0 ? n : got;
                break;
            }
            got += n;
        }
        if (fd >= 0) { (void)uos_close((uint64_t)fd); }
        if (got != (int64_t)sizeof(back)) {
            ++read_errors;
            last_error = got;
        } else {
            bool same = true;
            for (unsigned j = 0; j < sizeof(back); ++j) { same = same && back[j] == buffer[j]; }
            if (same) {
                ++ok;
            } else {
                ++corrupt;
            }
        }
        (void)uos_remove(path, false);
    }
    uos_puts("faultchk files");
    field("ops", count);
    field("ok", ok);
    field("write_errors", write_errors);
    field("read_errors", read_errors);
    field("corrupt", corrupt);
    field("last_read", (uint64_t)(last_error < 0 ? -last_error : last_error));
    uos_puts("\n");
    return corrupt ? 1 : 0;
}

/* WINDOW datagrams per round; each carries its index, and an echo
 * must match the datagram with that index byte for byte. */
enum { WINDOW = 1, MAX_DATAGRAMS = 1 << 20 }; /* a UDP socket holds one datagram each way */
static uint8_t seen[MAX_DATAGRAMS / 8];

static void fill(uint64_t id, unsigned char *out)
{
    for (unsigned j = 0; j < UOS_UDP_MAX_BYTES; ++j) { out[j] = pattern(id, j); }
    out[0] = (uint8_t)id;
    out[1] = (uint8_t)(id >> 8);
    out[2] = (uint8_t)(id >> 16);
}

static int udp(const uint8_t ip[4], uint64_t port, uint64_t count)
{
    if (count > MAX_DATAGRAMS) { count = MAX_DATAGRAMS; }
    struct uos_udp_peer peer = {.port = (uint16_t)port};
    for (unsigned i = 0; i < 4; ++i) { peer.ipv4[i] = ip[i]; }
    int64_t socket = uos_udp_open(&peer);
    if (socket < 0) {
        uos_puts("faultchk udp: open failed\n");
        return 2;
    }
    uint64_t sent = 0, echoed = 0, duplicate = 0, send_errors = 0, corrupt = 0;
    int64_t last_error = 0;
    while (sent < count) {
        /* A round: WINDOW datagrams, then echoes until 200 ms pass quietly
         * (QEMU's user networking on Windows can take tens of ms). */
        uint64_t round_start = sent, round_end = sent + WINDOW < count ? sent + WINDOW : count, arrived = 0;
        while (sent < round_end) {
            fill(sent, buffer);
            int64_t r = uos_udp_send((uint64_t)socket, buffer, UOS_UDP_MAX_BYTES);
            if (r == UOS_EAGAIN) {
                (void)uos_sleep_ms(1);
                continue;
            }
            if (r != UOS_UDP_MAX_BYTES) {
                ++send_errors;
                last_error = r;
            }
            ++sent;
        }
        while (arrived < round_end - round_start) {
            int64_t got = uos_udp_recv((uint64_t)socket, back, UOS_UDP_MAX_BYTES, 200);
            if (got < 0) {
                if (got != UOS_ETIMEDOUT && got != UOS_EAGAIN) { last_error = got; }
                break;
            }
            uint64_t id = back[0] | (uint64_t)back[1] << 8 | (uint64_t)back[2] << 16;
            fill(id, buffer);
            bool same = got == UOS_UDP_MAX_BYTES && id < sent;
            for (unsigned j = 0; same && j < UOS_UDP_MAX_BYTES; ++j) { same = back[j] == buffer[j]; }
            if (!same) {
                ++corrupt;
            } else if (seen[id / 8] & (1u << (id % 8))) {
                ++duplicate;
            } else {
                seen[id / 8] |= (uint8_t)(1u << (id % 8));
                ++echoed;
                arrived += id >= round_start;
            }
        }
    }
    (void)uos_udp_close((uint64_t)socket);
    uos_puts("faultchk udp");
    field("sent", sent);
    field("echoed", echoed);
    field("lost", sent - echoed - send_errors);
    field("duplicate", duplicate);
    field("send_errors", send_errors);
    field("corrupt", corrupt);
    field("last_error", (uint64_t)(last_error < 0 ? -last_error : last_error));
    uos_puts("\n");
    return corrupt ? 1 : 0;
}

/* Send without waiting; check every echo that comes back. A socket holds
 * one datagram each way, so most echoes are overwritten: only the
 * transmit path is loaded fully. */
static int udp_flood(const uint8_t ip[4], uint64_t port, uint64_t count)
{
    struct uos_udp_peer peer = {.port = (uint16_t)port};
    for (unsigned i = 0; i < 4; ++i) { peer.ipv4[i] = ip[i]; }
    int64_t socket = uos_udp_open(&peer);
    if (socket < 0) {
        uos_puts("faultchk udpflood: open failed\n");
        return 2;
    }
    uint64_t sent = 0, echoes = 0, send_errors = 0, corrupt = 0;
    int64_t last_error = 0;
    while (sent < count) {
        fill(sent, buffer);
        int64_t r = uos_udp_send((uint64_t)socket, buffer, UOS_UDP_MAX_BYTES);
        if (r == UOS_EAGAIN) {
            (void)uos_sleep_ms(1);
        } else {
            if (r != UOS_UDP_MAX_BYTES) {
                ++send_errors;
                last_error = r;
            }
            ++sent;
        }
        int64_t got = uos_udp_recv((uint64_t)socket, back, UOS_UDP_MAX_BYTES, 0);
        if (got >= 0) {
            uint64_t id = back[0] | (uint64_t)back[1] << 8 | (uint64_t)back[2] << 16;
            fill(id, buffer);
            bool same = got == UOS_UDP_MAX_BYTES && id < sent;
            for (unsigned j = 0; same && j < UOS_UDP_MAX_BYTES; ++j) { same = back[j] == buffer[j]; }
            same ? ++echoes : ++corrupt;
        }
    }
    (void)uos_udp_close((uint64_t)socket);
    uos_puts("faultchk udpflood");
    field("sent", sent);
    field("echoes", echoes);
    field("send_errors", send_errors);
    field("corrupt", corrupt);
    field("last_error", (uint64_t)(last_error < 0 ? -last_error : last_error));
    uos_puts("\n");
    return corrupt ? 1 : 0;
}

static int tcp(const uint8_t ip[4], uint64_t port, uint64_t bytes)
{
    struct uos_tcp_peer peer = {.port = (uint16_t)port};
    for (unsigned i = 0; i < 4; ++i) { peer.ipv4[i] = ip[i]; }
    int64_t start = uos_time_ms(), socket = uos_tcp_open(&peer);
    int64_t result = socket > 0 ? tcp_wait_connected((uint64_t)socket, start + 20000) : socket;
    uint64_t done = 0, corrupt = 0;
    /* Echo in 512-byte rounds: write a chunk, read it back, compare. */
    while (!result && done < bytes) {
        unsigned n = bytes - done < UOS_TCP_MAX_BYTES ? (unsigned)(bytes - done) : UOS_TCP_MAX_BYTES;
        for (unsigned j = 0; j < n; ++j) { buffer[j] = pattern(1, (unsigned)(done + j)); }
        result = tcp_write_all((uint64_t)socket, buffer, n, uos_time_ms() + 30000);
        if (!result) { result = tcp_read_exact((uint64_t)socket, back, n, uos_time_ms() + 30000); }
        if (!result) {
            for (unsigned j = 0; j < n; ++j) { corrupt += back[j] != buffer[j]; }
            done += n;
        }
    }
    if (socket > 0) { (void)uos_tcp_close((uint64_t)socket); }
    uos_puts("faultchk tcp");
    field("bytes", bytes);
    field("echoed", done);
    field("corrupt", corrupt);
    field("error", (uint64_t)(result < 0 ? -result : result));
    field("ms", (uint64_t)(uos_time_ms() - start));
    uos_puts("\n");
    return corrupt ? 1 : done == bytes ? 0 : 3;
}

int app_main(void)
{
    char mode[12], a[24], b[24], c[24];
    uint64_t count, port;
    uint8_t ip[4];
    unsigned argc = (unsigned)uos_argc();
    if (argc == 3 && uos_arg(1, mode, sizeof(mode)) >= 0 && uos_arg(2, a, sizeof(a)) >= 0 && same(mode, "files") &&
        parse(a, &count)) {
        return files(count);
    }
    if (argc == 5 && uos_arg(1, mode, sizeof(mode)) >= 0 && uos_arg(2, a, sizeof(a)) >= 0 &&
        uos_arg(3, b, sizeof(b)) >= 0 && uos_arg(4, c, sizeof(c)) >= 0 && ipv4(a, ip) && parse(b, &port) && port &&
        port < 65536 && parse(c, &count)) {
        if (same(mode, "udp")) { return udp(ip, port, count); }
        if (same(mode, "udpflood")) { return udp_flood(ip, port, count); }
        if (same(mode, "tcp")) { return tcp(ip, port, count); }
    }
    uos_puts("Usage: faultchk files COUNT | faultchk udp|udpflood|tcp IPv4 PORT COUNT|BYTES\n");
    return 2;
}
