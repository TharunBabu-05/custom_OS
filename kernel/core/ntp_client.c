/* Continuous NTP time sync (task 591). Every poll interval the client sends
 * a burst of four requests to one configured server and keeps the reply
 * with the shortest round trip, rejecting transient delay spikes across
 * polls. The first sync, and later forward offsets
 * over 128 ms, step UTC; everything else is slewed at most 500 ppm while
 * the frequency follows the offset (include/ntp_clock.h), so UTC never
 * moves backward. Runs from the network worker service loop. */
#include "ntp_client.h"
#include "app_args.h"
#include "console.h"
#include "cpu.h"
#include "network_session.h"
#include "ntp_clock.h"
#include "rng200.h"
#include "sntp.h"
#include "trust_time.h"
#include "udp.h"

enum {
    NTP_OWNER = 1,
    NTP_BURST = 4,
    NTP_POLL_DEFAULT = 16,
    NTP_POLL_MIN = 4,
    NTP_POLL_MAX = 1024,
    NTP_REPLY_MS = 1000,
    NTP_GAP_MS = 250,
};
#define NTP_STEP_LIMIT_NS (300LL * NTP_NS) /* as ntpdate: refuse a jump over five minutes */

struct ntp_state {
    bool active, waiting, best_valid, synced, busy;
    struct uos_udp_peer peer;
    int64_t socket;
    unsigned poll_seconds, burst_sent;
    uint64_t next_send, sent_at, origin;
    int64_t t1, best_offset, best_delay, last_offset, last_delay;
    struct ntp_delay_filter delay_filter;
    uint64_t polls, replies, timeouts, rejected, steps, slews, send_errors;
    uint64_t filtered;
};
static struct ntp_state ntp;

static uint64_t ticks_per_ms(void) { return timer_frequency() / 1000 + 1; }
/* The local timescale: disciplined UTC once set, the counter before. */
static int64_t local_now(uint64_t ticks)
{
    int64_t ns;
    if (system_utc_ns(&ns)) { return ns; }
    uint64_t hz = timer_frequency();
    return (int64_t)((ticks / hz) * (uint64_t)NTP_NS + (ticks % hz) * (uint64_t)NTP_NS / hz);
}

static void close_socket(void)
{
    if (ntp.socket > 0) { (void)udp_close(NTP_OWNER, (uint64_t)ntp.socket); }
    ntp.socket = 0;
    ntp.waiting = false;
}

static void apply_best(uint64_t now)
{
    ++ntp.polls;
    ntp.burst_sent = 0;
    ntp.next_send = now + (uint64_t)ntp.poll_seconds * timer_frequency();
    if (!ntp.best_valid) { return; }
    ntp.best_valid = false;
    if (!ntp_delay_accept(&ntp.delay_filter, ntp.best_delay)) {
        ++ntp.filtered;
        return;
    }
    int64_t offset = ntp.best_offset;
    ntp.last_offset = offset;
    ntp.last_delay = ntp.best_delay;
    int64_t unused;
    bool set = system_utc_ns(&unused);
    if (set && offset > NTP_STEP_LIMIT_NS) {
        console_write("NTP correction exceeds five minutes; sync stopped. Check the server or clear UTC.\n");
        ntp.active = false;
        close_socket();
        return;
    }
    if (!set || offset > NTP_STEP_NS) {
        if (system_utc_step_ns(local_now(timer_ticks()) + offset)) {
            ++ntp.steps;
            ntp.synced = true;
        }
        return;
    }
    if (system_utc_discipline(offset)) {
        ++ntp.slews;
        ntp.synced = true;
    }
}

static void send_request(uint64_t now)
{
    if (ntp.socket <= 0) {
        ntp.socket = udp_open(NTP_OWNER, &ntp.peer);
        if (ntp.socket <= 0) {
            ++ntp.send_errors;
            ntp.socket = 0;
            apply_best(now);
            return;
        }
    }
    unsigned char noise = 0, packet[SNTP_PACKET_BYTES];
    (void)platform_random_bytes(&noise, 1);
    ntp.t1 = local_now(now);
    /* The low fraction bits are random, so a reply must echo this request. */
    ntp.origin = ntp_stamp_from_ns(ntp.t1) ^ noise;
    ntp_request(packet, ntp.origin);
    if (udp_send(NTP_OWNER, (uint64_t)ntp.socket, packet, sizeof(packet), now / ticks_per_ms()) != sizeof(packet)) {
        ++ntp.send_errors;
        close_socket();
        apply_best(now);
        return;
    }
    ntp.waiting = true;
    ntp.sent_at = now;
    ++ntp.burst_sent;
}

static void receive_reply(uint64_t now)
{
    unsigned char packet[SNTP_PACKET_BYTES + 1];
    for (unsigned tries = 0; tries < 4 && ntp.waiting; ++tries) {
        int64_t bytes = udp_recv(NTP_OWNER, (uint64_t)ntp.socket, packet, sizeof(packet));
        if (bytes == UOS_EAGAIN) { break; }
        int64_t t2, t3;
        if (bytes == SNTP_PACKET_BYTES && ntp_reply_times(packet, (size_t)bytes, ntp.origin, &t2, &t3)) {
            int64_t t4 = local_now(timer_ticks()), offset, delay;
            ntp_measure(ntp.t1, t2, t3, t4, &offset, &delay);
            ++ntp.replies;
            ntp.waiting = false;
            if (delay >= 0 && (!ntp.best_valid || delay < ntp.best_delay)) {
                ntp.best_valid = true;
                ntp.best_offset = offset;
                ntp.best_delay = delay;
            }
        } else if (bytes < 0 && bytes != UOS_EMSGSIZE) {
            close_socket();
        } else {
            ++ntp.rejected;
        }
    }
    if (ntp.waiting && now - ntp.sent_at > NTP_REPLY_MS * ticks_per_ms()) {
        ++ntp.timeouts;
        ntp.waiting = false;
    }
    if (!ntp.waiting) {
        if (ntp.burst_sent >= NTP_BURST || ntp.socket <= 0) {
            apply_best(now);
        } else {
            ntp.next_send = now + NTP_GAP_MS * ticks_per_ms();
        }
    }
}

void ntp_client_service(void)
{
    if (!ntp.active || ntp.busy || !timer_frequency()) { return; }
    ntp.busy = true;
    uint64_t now = timer_ticks();
    if (ntp.waiting) { receive_reply(now); }
    if (ntp.active && !ntp.waiting && (int64_t)(now - ntp.next_send) >= 0) { send_request(now); }
    ntp.busy = false;
}

static void signed_value(int64_t value)
{
    if (value < 0) { console_write("-"); }
    console_u64(value < 0 ? (uint64_t)(-value) : (uint64_t)value);
}

static void status(void)
{
    if (!ntp.active) {
        console_write("NTP off.\n");
        return;
    }
    int64_t freq, slew;
    system_utc_discipline_state(&freq, &slew);
    console_write("NTP server=");
    for (unsigned i = 0; i < 4; ++i) {
        console_u64(ntp.peer.ipv4[i]);
        console_write(i < 3 ? "." : ":");
    }
    console_u64(ntp.peer.port);
    console_write(ntp.synced ? " state=sync" : " state=wait");
    console_write(" poll_seconds=");
    console_u64(ntp.poll_seconds);
    console_write(" polls=");
    console_u64(ntp.polls);
    console_write(" replies=");
    console_u64(ntp.replies);
    console_write(" timeouts=");
    console_u64(ntp.timeouts);
    console_write(" rejected=");
    console_u64(ntp.rejected);
    console_write(" filtered=");
    console_u64(ntp.filtered);
    console_write(" steps=");
    console_u64(ntp.steps);
    console_write(" slews=");
    console_u64(ntp.slews);
    console_write(" offset_us=");
    signed_value(ntp.last_offset / 1000);
    console_write(" delay_us=");
    signed_value(ntp.last_delay / 1000);
    console_write(" freq_ppb=");
    signed_value(freq);
    console_write(" slew_us=");
    signed_value(slew / 1000);
    console_write("\n");
}

static bool word(const char **line, const char *w)
{
    const char *p = *line;
    while (*w && *p == *w) {
        ++p;
        ++w;
    }
    if (*w || (*p && *p != ' ')) { return false; }
    while (*p == ' ') { ++p; }
    *line = p;
    return true;
}

bool ntp_command(const char *line)
{
    if (!word(&line, "ntp")) { return false; }
    if (!*line) {
        status();
        return true;
    }
    if (word(&line, "stop")) {
        close_socket();
        ntp.active = false;
        console_write("NTP stopped.\n");
        return true;
    }
    struct app_args args;
    unsigned port = 123, poll = NTP_POLL_DEFAULT;
    struct uos_udp_peer peer = {0};
    if (!word(&line, "start") || !app_args_parse(line, &args) || !args.count || args.count > 3 ||
        !network_parse_ipv4(args.bytes, peer.ipv4) ||
        (args.count >= 2 && (!app_args_uint(args.bytes + args.offset[1], 65535, &port) || !port)) ||
        (args.count == 3 &&
         (!app_args_uint(args.bytes + args.offset[2], NTP_POLL_MAX, &poll) || poll < NTP_POLL_MIN))) {
        console_write("Usage: ntp | ntp start IPv4 [PORT [POLL_SECONDS 4-1024]] | ntp stop\n");
        return true;
    }
    close_socket();
    peer.port = (uint16_t)port;
    ntp = (struct ntp_state){.active = true, .peer = peer, .poll_seconds = poll, .next_send = timer_ticks()};
    console_write("NTP started; the first burst steps an unset clock.\n");
    return true;
}
