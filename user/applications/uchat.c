#include "btree.h"
#include "crypto.h"
#include "http_net.h"
#include "native_dev.h"
#include "tcp_io.h"
#include "text_io.h"
#include "websocket.h"

enum { ROOM = 8, HISTORY = 8, REPLY = HISTORY * BTREE_VALUE_BYTES + 32 };
static struct btree_data database;
static unsigned char image[BTREE_IMAGE_BYTES], anchor[PINNED_CERT_MAX];
static struct tls_net_server identity;
static struct tls13_channel tls;

static bool name(const char *word, size_t limit)
{
    size_t n = strlen(word);
    return n && n <= limit && strspn(word, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == n;
}
static bool printable(const char *text)
{
    for (; *text; ++text) {
        if ((unsigned char)*text < 32 || (unsigned char)*text > 126) { return false; }
    }
    return true;
}
static bool load(const char *store)
{
    struct uos_file_metadata info;
    int64_t status = uos_vfs_control(UOS_VFS_LSTAT, store, (uintptr_t)&info, 0);
    if (status == UOS_ENOENT) { return true; }
    size_t bytes;
    return !status && (info.mode & 0170000) == 0100000 && info.links == 1 &&
        dev_read(store, image, sizeof(image), &bytes) && btree_decode(image, bytes, &database);
}
static bool append(const char *store, const char *room, const char *message)
{
    if (!*message || !printable(message) || strlen(message) >= BTREE_VALUE_BYTES ||
        database.generation >= UINT64_C(999999999999)) {
        return false;
    }
    uint64_t generation = database.generation + 1;
    char key[BTREE_KEY_BYTES];
    int n = snprintf(key, sizeof(key), "%s:%012llu", room, (unsigned long long)generation);
    if (n <= 0 || (size_t)n >= sizeof(key)) { return false; }
    if (database.count == BTREE_RECORDS) {
        const char *oldest = NULL;
        for (unsigned i = 0; i < database.count; ++i) {
            const char *candidate = database.records[i].key;
            const char *sequence = strchr(candidate, ':');
            const char *current = oldest ? strchr(oldest, ':') : NULL;
            if (sequence && (!current || strcmp(sequence, current) < 0)) { oldest = candidate; }
        }
        if (!oldest) { return false; }
        char remove[BTREE_KEY_BYTES];
        (void)strlcpy(remove, oldest, sizeof(remove));
        if (!btree_delete(&database, remove)) { return false; }
    }
    if (!btree_put(&database, key, message)) { return false; }
    database.generation = generation;
    size_t bytes = btree_encode(&database, image, sizeof(image));
    return bytes && uos_replace(store, image, bytes) == (int64_t)bytes && !uos_sync();
}
static bool history(struct http1_io *io, const char *room)
{
    char reply[REPLY];
    size_t room_bytes = strlen(room), used = 0;
    unsigned found = 0;
    int first = (int)database.count;
    while (first > 0 && found < HISTORY) {
        const char *key = database.records[--first].key;
        found += !strncmp(key, room, room_bytes) && key[room_bytes] == ':';
    }
    for (unsigned i = (unsigned)first; i < database.count; ++i) {
        const struct btree_record *record = &database.records[i];
        if (strncmp(record->key, room, room_bytes) || record->key[room_bytes] != ':' || !printable(record->value)) {
            continue;
        }
        size_t n = strlen(record->value);
        if (n + 1 > sizeof(reply) - used) { break; }
        memcpy(reply + used, record->value, n);
        used += n;
        reply[used++] = '\n';
    }
    return websocket_send(io, 1, reply, used);
}
static bool service(struct http1_io *io, const char *store)
{
    struct http1_message request;
    if (http1_headers(io, &request, true) != 1 || !request.websocket || strncmp(request.path, "/room/", 6) ||
        !name(request.path + 6, ROOM) || !websocket_upgrade(io, &request)) {
        return true;
    }
    char command[BTREE_VALUE_BYTES + 8];
    unsigned opcode;
    size_t bytes;
    int rc = websocket_frame(io, true, &opcode, command, sizeof(command) - 1, &bytes);
    if (rc != 1 || opcode != 1 || memchr(command, 0, bytes)) { return true; }
    command[bytes] = 0;
    if (strcmp(command, "list")) {
        if (strncmp(command, "say ", 4) || !printable(command + 4) || !command[4] ||
            strlen(command + 4) >= BTREE_VALUE_BYTES) {
            (void)websocket_send(io, 1, "Invalid chat request\n", 21);
            return true;
        }
        if (!append(store, request.path + 6, command + 4)) { return false; }
    }
    (void)history(io, request.path + 6);
    return true;
}

/* Clients initiate TCP shutdown after reading the reply. Accept that FIN
 * before closing the server's write side so detached server slots can
 * retire after LAST-ACK, even when clients request rooms in quick bursts. */
static void drain(struct tls_net *tcp)
{
    unsigned char tail[128];
    int64_t deadline = uos_time_ms() + 700;
    while (tcp_read_until(tcp->socket, tail, sizeof(tail), deadline) > 0) {}
}

static int serve(const char *port, const char *key, const char *store, const char *duration)
{
    unsigned number, seconds;
    if (!text_count(port, 65535, &number) || number < 1024 || !text_count(duration, 240, &seconds) || !seconds ||
        !dev_data_path(store) || !tls_net_identity_bundle(&identity, key)) {
        return 2;
    }
    char lock[DEV_PATH];
    int n = snprintf(lock, sizeof(lock), "%s.lock", store);
    if (n < 0 || (size_t)n >= sizeof(lock)) { return 2; }
    int64_t lease = uos_open(lock, UOS_WRITE | UOS_CREATE);
    if (lease < 0) { return 1; }
    bool ok = load(store);
    int64_t listener = ok ? uos_tcp_listen((uint16_t)number) : UOS_ERROR;
    int64_t until = uos_time_ms() + 1000 * seconds;
    if (listener >= 0) { printf("uchat: TLS listening on port %u\n", number); }
    while (listener >= 0 && ok && uos_time_ms() < until) {
        int64_t ready = uos_socket_wait(UOS_EVENT_TCP, listener, UOS_EVENT_READ, 200);
        if (ready == UOS_ETIMEDOUT) { continue; }
        if (ready < 0 || (ready & (UOS_EVENT_HANGUP | UOS_EVENT_ERROR))) {
            ok = false;
            break;
        }
        if (!(ready & UOS_EVENT_READ)) { continue; }
        int64_t handle = uos_tcp_accept(listener);
        if (handle == UOS_EAGAIN) { continue; }
        if (handle < 0) {
            ok = false;
            break;
        }
        struct tls_net tcp = {.socket = (uint64_t)handle, .deadline = uos_time_ms() + 8000};
        struct tls13_io transport = tls_net_io(&tcp);
        if (tls13_accept(&tls, &transport, &identity.identity) == TLS13_CLIENT_OK) {
            struct http_net net = {&tcp, &tls};
            struct http1_io io = http_net_io(&net);
            ok = service(&io, store);
            drain(&tcp);
            (void)tls13_close(&tls);
        }
        tls_net_close(&tcp);
    }
    crypto_wipe(identity.key, sizeof(identity.key));
    if (listener >= 0) { (void)uos_tcp_close(listener); }
    (void)uos_close(lease);
    return ok && listener >= 0 ? 0 : 1;
}
static bool exchange(
    const struct uos_tcp_peer *peer, const char *host, const char *room, const struct tls13_certificate *root,
    const char *message)
{
    struct uos_utc_time now;
    struct tls_net tcp = {0};
    if (uos_utc_time(&now) || !tls_net_open(&tcp, peer)) { return false; }
    tcp.deadline = uos_time_ms() + 8000;
    struct tls13_io transport = tls_net_io(&tcp);
    struct tls13_roots roots = {.anchors = root, .count = 1, .now = now.unix_seconds};
    enum tls13_auth_result auth;
    if (tls13_connect(&tls, &transport, host, NULL, NULL, &roots, &auth) != TLS13_CLIENT_OK) {
        tls_net_close(&tcp);
        return false;
    }
    char route[16], reply[REPLY];
    snprintf(route, sizeof(route), "/room/%s", room);
    unsigned char random[20];
    struct http_net net = {&tcp, &tls};
    struct http1_io io = http_net_io(&net);
    unsigned op;
    size_t bytes;
    bool ok = !uos_random(random, sizeof(random)) && websocket_client_connect(&io, host, route, random) &&
        websocket_send_masked(&io, 1, message, strlen(message), random + 16) &&
        websocket_frame(&io, false, &op, reply, sizeof(reply), &bytes) == 1 && op == 1;
    for (size_t i = 0; ok && i < bytes; ++i) {
        if (((unsigned char)reply[i] < 32 && reply[i] != '\n') || (unsigned char)reply[i] > 126) { reply[i] = '?'; }
    }
    if (ok) { ok = text_write(reply, bytes); }
    (void)tls13_close(&tls);
    (void)uos_tcp_shutdown_write(tcp.socket);
    drain(&tcp);
    tls_net_close(&tcp);
    return ok;
}
static int client(const char *mode, char arg[][DEV_PATH], unsigned count)
{
    bool interactive = !strcmp(mode, "join"), post = !strcmp(mode, "send");
    if ((!interactive && !post && strcmp(mode, "list")) || count != ((post || interactive) ? 8u : 7u)) { return 2; }
    const char *address = arg[1], *port = arg[2], *host = arg[3], *trust = arg[4];
    if (!name(arg[5], ROOM) || (interactive && !name(arg[6], 16))) { return 2; }
    char room[ROOM + 1];
    (void)strlcpy(room, arg[5], sizeof(room));
    struct uos_tcp_peer peer;
    struct tls13_certificate root = {.der = anchor};
    if (!tls_net_peer(address, port, &peer) || !tls_file(trust, anchor, sizeof(anchor), &root.bytes)) { return 1; }
    const char *message = post ? arg[6] : "";
    char line[BTREE_VALUE_BYTES], request[BTREE_VALUE_BYTES + 4];
    for (;;) {
        if (interactive) {
            int64_t terminal = text_ansi_begin();
            if (terminal >= 0) {
                printf("\033[1;36m#%s\033[0m\n", room);
                if (uos_terminal_set_mode((unsigned)terminal)) { return 1; }
            } else {
                printf("#%s\n", room);
            }
        }
        int n;
        if (!*message) {
            n = snprintf(request, sizeof(request), "list");
        } else if (interactive) {
            n = snprintf(request, sizeof(request), "say %s: %s", arg[6], message);
        } else {
            n = snprintf(request, sizeof(request), "say %s", message);
        }
        if (!printable(message) || n < 0 || (size_t)n >= sizeof(request)) { return 2; }
        if (!exchange(&peer, host, room, &root, request)) {
            uos_puts("uchat: TLS or chat request failed\n");
            return 1;
        }
        if (!interactive) { return 0; }
        uos_puts("chat [message, /join ROOM, /refresh, /quit]> ");
        if (uos_readline(line, sizeof(line)) < 0 || !strcmp(line, "/quit")) { return 0; }
        if (!strncmp(line, "/join ", 6) && name(line + 6, ROOM)) {
            (void)strlcpy(room, line + 6, sizeof(room));
            message = "";
        } else {
            message = !strcmp(line, "/refresh") ? "" : line;
        }
    }
}
int app_main(void)
{
    unsigned argc = uos_argc();
    char arg[7][DEV_PATH];
    if (argc < 2 || argc > 8) { goto usage; }
    for (unsigned i = 1; i < argc; ++i) {
        if (uos_arg(i, arg[i - 1], sizeof(*arg)) <= 0) { return 2; }
    }
    int result =
        !strcmp(arg[0], "serve") ? (argc == 6 ? serve(arg[1], arg[2], arg[3], arg[4]) : 2) : client(arg[0], arg, argc);
    if (result != 2) { return result; }
usage:
    uos_puts(
        "Usage: uchat serve PORT IDENTITY /data/DB SECONDS\n"
        "       uchat list ADDRESS PORT HOST ROOT.DER ROOM\n"
        "       uchat join ADDRESS PORT HOST ROOT.DER ROOM NAME\n"
        "       uchat send ADDRESS PORT HOST ROOT.DER ROOM 'NAME: MESSAGE'\n");
    return 2;
}
