#include "http_net.h"
#include "stdio.h"
#include "text_io.h"
#include "websocket.h"
#include <string.h>

static const char page[] =
    "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content='width=device-width'>"
    "<title>OurOS system monitor</title><style>"
    "body{font:1rem system-ui;background:#101722;color:#f3f6fa;max-width:48rem;margin:3rem auto;padding:0 1rem}"
    "h1{font-size:2rem}dl{border:1px solid #516078;border-radius:.5rem;padding:1rem;display:grid;"
    "grid-template-columns:1fr 1fr;gap:.7rem}dt,dd{margin:0}dd{text-align:right;font-variant-numeric:tabular-nums}"
    "</style><h1>OurOS system monitor</h1><p id=status role=status>Connecting</p>"
    "<dl><dt>Uptime</dt><dd id=uptime></dd><dt>Online CPUs</dt><dd id=cores></dd>"
    "<dt>Runnable processes</dt><dd id=tasks></dd><dt>Free memory</dt><dd id=memory></dd>"
    "<dt>TCP connections</dt><dd id=tcp></dd><dt>TCP received</dt><dd id=rx></dd>"
    "<dt>TCP sent</dt><dd id=tx></dd><dt>UDP received</dt><dd id=udp></dd></dl>"
    "<script>const el=id=>document.getElementById(id),set=(id,v)=>el(id).textContent=v;"
    "const w=new WebSocket('ws://'+location.host+'/stats');"
    "w.onopen=()=>set('status','Live');w.onclose=()=>set('status','Disconnected');"
    "w.onmessage=e=>{const d=JSON.parse(e.data),fmt=v=>v.toLocaleString();"
    "set('uptime',fmt(Math.floor(d.uptime_ms/1000))+' s');set('cores',d.online_cpus);"
    "set('tasks',d.runnable);set('memory',fmt(d.free_kib)+' KiB');set('tcp',d.tcp_connections);"
    "set('rx',fmt(d.tcp_rx)+' B');set('tx',fmt(d.tcp_tx)+' B');set('udp',fmt(d.udp_rx)+' datagrams');};</script></html>";

static bool proc_text(const char *path, char *buffer, size_t capacity)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    int64_t bytes = uos_read((uint64_t)fd, buffer, capacity - 1);
    int64_t closed = uos_close((uint64_t)fd);
    if (bytes <= 0 || (size_t)bytes == capacity - 1 || closed) { return false; }
    buffer[bytes] = 0;
    return true;
}

static bool snapshot(struct http1_io *io)
{
    struct uos_system_stats system;
    struct uos_net_stats network;
    char json[384], proc[384];
    unsigned long long seconds, total, available;
    unsigned fraction, cpus, tcp4 = 0;
    if (!proc_text("/proc/uptime", proc, sizeof(proc)) || sscanf(proc, "%llu.%2u", &seconds, &fraction) != 2 ||
        !proc_text("/proc/meminfo", proc, sizeof(proc)) ||
        sscanf(proc, "MemTotal: %llu kB MemFree: %llu", &total, &available) != 2 ||
        !proc_text("/proc/cpuinfo", proc, sizeof(proc))) {
        return false;
    }
    const char *online = strstr(proc, "online CPUs");
    if (!online || sscanf(online, "online CPUs : %u", &cpus) != 1 || !proc_text("/proc/net/tcp", proc, sizeof(proc)) ||
        uos_system_stats(&system) || uos_net_stats(&network)) {
        return false;
    }
    for (const char *start = proc, *end; (end = strchr(start, '\n')) != NULL; start = end + 1) {
        if (end - start >= 3 && !memcmp(end - 3, " 01", 3)) { ++tcp4; }
    }
    int n = snprintf(
        json, sizeof(json),
        "{\"uptime_ms\":%llu,\"online_cpus\":%u,\"runnable\":%u,\"free_kib\":%llu,"
        "\"total_kib\":%llu,\"tcp_connections\":%u,\"ipv4_tcp_connections\":%u,"
        "\"tcp_rx\":%llu,\"tcp_tx\":%llu,\"udp_rx\":%llu}",
        seconds * 1000 + fraction * 10, cpus, system.runnable, available, total, network.tcp.established, tcp4,
        (unsigned long long)network.tcp.bytes_rx, (unsigned long long)network.tcp.bytes_tx,
        (unsigned long long)network.udp.datagrams_rx);
    return n > 0 && (size_t)n < sizeof(json) && websocket_send(io, 1, json, (size_t)n);
}

static void serve(uint64_t socket, int64_t deadline)
{
    int64_t start = uos_time_ms();
    struct tls_net tcp = {.socket = socket, .deadline = start + 3000 < deadline ? start + 3000 : deadline};
    struct http_net net = {&tcp, NULL};
    struct http1_io io = http_net_io(&net);
    struct http1_message request;
    if (http1_headers(&io, &request, true) != 1) { return; }
    if (!request.websocket && text_equal(request.path, "/")) {
        char head[256];
        int len = snprintf(
            head, sizeof(head),
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %u\r\nCache-Control: no-store\r\nConnection: close\r\n"
            "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n\r\n",
            (unsigned)sizeof(page) - 1);
        if (len > 0 && (size_t)len < sizeof(head) && io.write(io.context, head, (size_t)len)) {
            (void)io.write(io.context, page, sizeof(page) - 1);
        }
        return;
    }
    if (!request.websocket || !text_equal(request.path, "/stats") || !websocket_upgrade(&io, &request)) { return; }
    int64_t next = 0;
    while (uos_time_ms() < deadline) {
        int64_t now = uos_time_ms();
        tcp.deadline = now + 1500 < deadline ? now + 1500 : deadline;
        if (now >= next) {
            if (!snapshot(&io)) { return; }
            next = now + 1000;
        }
        int64_t wait = next - uos_time_ms();
        if (deadline - next < 0) { wait = deadline - uos_time_ms(); }
        if (wait < 0) { wait = 0; }
        int64_t ready = io.first < io.last ? UOS_EVENT_READ
                                           : uos_socket_wait(UOS_EVENT_TCP, socket, UOS_EVENT_READ, (unsigned)wait);
        if (ready < 0) { return; }
        if ((ready & (UOS_EVENT_READ | UOS_EVENT_HANGUP)) && websocket_control(&io) <= 0) { return; }
    }
}

int app_main(void)
{
    char p[8], s[8];
    unsigned port = 8080, seconds = 120;
    int64_t argc = uos_argc();
    if (argc > 3 || (argc >= 2 && (uos_arg(1, p, sizeof(p)) <= 0 || !text_count(p, 65535, &port) || !port)) ||
        (argc == 3 && (uos_arg(2, s, sizeof(s)) <= 0 || !text_count(s, 300, &seconds) || !seconds))) {
        uos_puts("Usage: webstat [PORT [SECONDS]]\n");
        return 2;
    }
    int64_t listener = uos_tcp_listen((uint16_t)port);
    if (listener < 0) {
        uos_puts("webstat: TCP listen failed\n");
        return 1;
    }
    printf("webstat: listening on port %u\n", port);
    int64_t deadline = uos_time_ms() + (int64_t)seconds * 1000;
    for (;;) {
        int64_t wait = deadline - uos_time_ms();
        if (wait <= 0) { break; }
        int64_t ready =
            uos_socket_wait(UOS_EVENT_TCP, (uint64_t)listener, UOS_EVENT_READ, (unsigned)(wait > 1000 ? 1000 : wait));
        if (ready < 0) { break; }
        int64_t socket = uos_tcp_accept((uint64_t)listener);
        if (socket == UOS_EAGAIN) { continue; }
        if (socket < 0) { break; }
        serve((uint64_t)socket, deadline);
        (void)uos_tcp_shutdown_write((uint64_t)socket);
        (void)uos_socket_wait(UOS_EVENT_TCP, (uint64_t)socket, UOS_EVENT_FIN_ACK, 500);
        (void)uos_tcp_close((uint64_t)socket);
    }
    (void)uos_tcp_close((uint64_t)listener);
    return 0;
}
