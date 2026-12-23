
#include "btree.h"
#include "crypto.h"
#include "native_dev.h"
#include "tcp_io.h"
#include "text_io.h"
#include "tls_net.h"

enum { NODES = 3, LINKS = 3, LOG_MAX = 32, KEY_BYTES = 20, VALUE_BYTES = 36, MAC_BYTES = 32 };
enum role { FOLLOWER, CANDIDATE, LEADER };
enum rpc_kind { HELLO = 1, VOTE, VOTE_REPLY, APPEND, APPEND_REPLY, PUT, GET, STATUS, RESULT, DROP };
struct entry {
    uint32_t term;
    char key[KEY_BYTES], value[VALUE_BYTES];
};
struct message {
    uint32_t kind, from, term, index, previous_term, commit, ok;
    struct entry entry;
    uint8_t tag[MAC_BYTES];
};
_Static_assert(sizeof(struct message) == 120, "Raft wire format");
struct stable {
    uint32_t term, vote, count, commit;
    struct entry log[LOG_MAX];
};
struct connection {
    uint64_t handle;
    unsigned peer;
    size_t received;
    struct message input;
    unsigned pending;
    uint32_t pending_term;
    int64_t started;
    bool outgoing;
};
static struct stable disk;
static struct btree_data tree;
static uint8_t image[BTREE_IMAGE_BYTES], psk[32];
static char path[DEV_PATH];
static enum role role;
static unsigned node, votes, leader, next[NODES + 1], match[NODES + 1];
static int64_t election, heartbeat, retry[NODES + 1], isolated;
static uint32_t salt;
static struct uos_tcp_peer peers[NODES + 1];
static struct connection links[LINKS];
static bool failed;

static bool word(const char *text, size_t cap, bool key)
{
    size_t n = strnlen(text, cap);
    if (n == cap || (key && !n)) { return false; }
    for (size_t i = 0; i < n; ++i) {
        unsigned c = (uint8_t)text[i];
        if (c <= 32 || c >= 127 || c == ':' || c == '/') { return false; }
    }
    return true;
}
static uint32_t term_at(unsigned index) { return index ? disk.log[index - 1].term : 0; }
static void key_at(char key[16], unsigned i) { (void)snprintf(key, 16, "log%02u", i); }
static bool save(void)
{
    memset(&tree, 0, sizeof(tree));
    tree.generation = (uint64_t)disk.term + 1;
    char row[BTREE_VALUE_BYTES], key[16];
    int n = snprintf(row, sizeof(row), "%u %u %u %u", disk.term, disk.vote, disk.count, disk.commit);
    if (n < 0 || (size_t)n >= sizeof(row) || !btree_put(&tree, "state", row)) { return false; }
    for (unsigned i = 0; i < disk.count; ++i) {
        const struct entry *entry = &disk.log[i];
        key_at(key, i);
        n = snprintf(row, sizeof(row), "%u:%s:%s", entry->term, entry->key, entry->value);
        if (n < 0 || (size_t)n >= sizeof(row) || !btree_put(&tree, key, row)) { return false; }
    }
    size_t bytes = btree_encode(&tree, image, sizeof(image));
    return bytes && uos_replace(path, image, bytes) == (int64_t)bytes && !uos_sync();
}
static bool restore(void)
{
    struct uos_file_metadata info;
    int64_t status = uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&info, 0);
    if (status == UOS_ENOENT) { return save(); }
    if (status || (info.mode & 0170000) != 0100000 || info.links != 1) { return false; }
    size_t bytes;
    if (!dev_read(path, image, sizeof(image), &bytes) || !btree_decode(image, bytes, &tree)) { return false; }
    const char *state = btree_get(&tree, "state");
    if (!state || sscanf(state, "%u %u %u %u", &disk.term, &disk.vote, &disk.count, &disk.commit) != 4 ||
        disk.vote > NODES || disk.count > LOG_MAX || disk.commit > disk.count || tree.count != disk.count + 1) {
        return false;
    }
    for (unsigned i = 0; i < disk.count; ++i) {
        char key[16];
        key_at(key, i);
        const char *row = btree_get(&tree, key), *delimiter = row ? strchr(row, ':') : NULL;
        if (!delimiter || delimiter - row > 10 || delimiter == row) { return false; }
        char number[12];
        size_t digits = (size_t)(delimiter - row);
        memcpy(number, row, digits);
        number[digits] = 0;
        struct entry *entry = &disk.log[i];
        if (!text_count(number, UINT32_MAX, &entry->term) || !entry->term || entry->term > disk.term ||
            (i && entry->term < term_at(i))) {
            return false;
        }
        row = delimiter + 1;
        delimiter = strchr(row, ':');
        if (!delimiter || (size_t)(delimiter - row) >= sizeof(entry->key) ||
            strnlen(delimiter + 1, sizeof(entry->value)) >= sizeof(entry->value)) {
            return false;
        }
        memcpy(entry->key, row, (size_t)(delimiter - row));
        (void)strlcpy(entry->value, delimiter + 1, sizeof(entry->value));
        if (!word(entry->key, sizeof(entry->key), false) || !word(entry->value, sizeof(entry->value), false)) {
            return false;
        }
    }
    return true;
}
static bool durable(void)
{
    if (save()) { return true; }
    failed = true;
    uos_puts("uraft: durable state write failed\n");
    return false;
}
static void deadline(int64_t now)
{
    salt ^= salt << 13;
    salt ^= salt >> 17;
    salt ^= salt << 5;
    election = now + 950 + node * 120 + salt % 340;
}
static void follower(uint32_t term, int64_t now)
{
    role = FOLLOWER;
    leader = 0;
    votes = 0;
    deadline(now);
    if (term > disk.term) {
        disk.term = term;
        disk.vote = 0;
        (void)durable();
    }
}
static bool sign_message(const struct message *m, uint8_t mac[32])
{
    static const char label[] = "OurOS Raft prototype v1";
    const struct crypto_span spans[] = {{label, sizeof(label) - 1}, {m, offsetof(struct message, tag)}};
    return hmac_sha256(psk, sizeof(psk), spans, 2, mac);
}
static bool valid(const struct message *m)
{
    uint8_t digest[32];
    return m->kind >= HELLO && m->kind <= DROP && m->from <= NODES && sign_message(m, digest) &&
        crypto_equal(digest, m->tag, sizeof(digest));
}
static bool send_message(uint64_t handle, struct message *m)
{
    m->from = node;
    return sign_message(m, m->tag) && !tcp_write_all(handle, m, sizeof(*m), uos_time_ms() + 250);
}
static void disconnect(struct connection *c)
{
    (void)uos_tcp_close(c->handle);
    *c = (struct connection){0};
}
static struct connection *peer_link(unsigned peer)
{
    for (unsigned i = 0; i < LINKS; ++i) {
        if (links[i].handle && links[i].peer == peer && !links[i].outgoing) { return &links[i]; }
    }
    return NULL;
}
static void elect(int64_t now)
{
    if (disk.term == UINT32_MAX) {
        failed = true;
        return;
    }
    role = CANDIDATE;
    leader = 0;
    ++disk.term;
    disk.vote = node;
    votes = 1u << node;
    deadline(now);
    if (!durable()) { return; }
    struct message request = {
        .kind = VOTE, .term = disk.term, .index = disk.count, .previous_term = term_at(disk.count)};
    for (unsigned i = 1; i <= NODES; ++i) {
        struct connection *c = peer_link(i);
        if (c && !send_message(c->handle, &request)) { disconnect(c); }
    }
}
static void become_leader(int64_t now)
{
    role = LEADER;
    leader = node;
    heartbeat = now;
    for (unsigned i = 1; i <= NODES; ++i) {
        next[i] = disk.count + 1;
        match[i] = 0;
    }
    if (disk.count < LOG_MAX) {
        disk.log[disk.count++] = (struct entry){.term = disk.term};
        if (!durable()) { return; }
    }
    printf("uraft: leader node=%u term=%u\n", node, disk.term);
}
static void heartbeat_all(int64_t now)
{
    heartbeat = now + 220;
    for (unsigned i = 1; i <= NODES; ++i) {
        struct connection *c = peer_link(i);
        if (!c) { continue; }
        unsigned index = next[i] - 1;
        struct message req = {
            .kind = APPEND, .term = disk.term, .index = index, .previous_term = term_at(index), .commit = disk.commit};
        if (index < disk.count) { req.entry = disk.log[index]; }
        if (!send_message(c->handle, &req)) { disconnect(c); }
    }
}
static void commit(void)
{
    for (unsigned i = disk.count; i > disk.commit; --i) {
        unsigned copies = 1;
        for (unsigned j = 1; j <= NODES; ++j) {
            if (j != node && match[j] >= i) { ++copies; }
        }
        if (copies >= 2 && term_at(i) == disk.term) {
            disk.commit = i;
            (void)durable();
            heartbeat = 0;
            return;
        }
    }
}
static void append_reply(struct message *reply, const struct message *req, int64_t now)
{
    if (req->term < disk.term || req->index > LOG_MAX || req->entry.term > req->term ||
        (req->entry.term &&
         (req->index == LOG_MAX || !word(req->entry.key, KEY_BYTES, false) ||
          !word(req->entry.value, VALUE_BYTES, false)))) {
        return;
    }
    role = FOLLOWER;
    leader = req->from;
    deadline(now);
    if (req->index > disk.count || term_at(req->index) != req->previous_term) { return; }
    bool changed = false;
    unsigned matched = req->index;
    if (req->entry.term) {
        ++matched;
        if (matched > disk.count || term_at(matched) != req->entry.term) {
            if (matched <= disk.commit) { return; }
            disk.count = matched;
            disk.log[matched - 1] = req->entry;
            changed = true;
        }
    }
    unsigned apply = req->commit < matched ? req->commit : matched;
    if (apply > disk.commit) {
        disk.commit = apply;
        changed = true;
    }
    if (!changed || durable()) {
        reply->ok = 1;
        reply->index = matched;
    }
}
static const char *get(const char *key)
{
    for (unsigned i = disk.commit; i > 0; --i) {
        if (!strcmp(disk.log[i - 1].key, key)) { return disk.log[i - 1].value; }
    }
    return NULL;
}
static bool client(struct connection *c, const struct message *req, int64_t now)
{
    struct message result = {.kind = RESULT, .term = disk.term, .index = disk.commit, .commit = leader, .ok = 1};
    if (req->kind == STATUS) {
        (void)strlcpy(
            result.entry.value,
            role == LEADER          ? "leader"
                : role == CANDIDATE ? "candidate"
                                    : "follower",
            sizeof(result.entry.value));
    } else if (req->kind == DROP) {
        if (req->index > 8000) { return false; }
        isolated = now + req->index;
    } else if (!word(req->entry.key, KEY_BYTES, true)) {
        result.ok = 0;
    } else if (req->kind == GET) {
        const char *value = get(req->entry.key);
        result.ok = value != NULL;
        if (value) { (void)strlcpy(result.entry.value, value, sizeof(result.entry.value)); }
    } else if (req->kind == PUT) {
        if (role == LEADER && now >= isolated && disk.count < LOG_MAX && word(req->entry.value, VALUE_BYTES, false) &&
            !c->pending) {
            struct entry entry = req->entry;
            entry.term = disk.term;
            disk.log[disk.count++] = entry;
            if (!durable()) { return false; }
            c->pending = disk.count;
            c->pending_term = entry.term;
            heartbeat = 0;
            return true;
        }
        result.ok = 0;
    } else {
        return false;
    }
    return send_message(c->handle, &result);
}
static bool process_message(struct connection *c, const struct message *req, int64_t now)
{
    if (!valid(req)) { return false; }
    if (!req->from) { return !c->peer && client(c, req, now); }
    if (req->from == node || (c->peer && c->peer != req->from)) { return false; }
    if (req->kind == HELLO) {
        struct connection *existing = peer_link(req->from);
        if (existing && existing != c) { return false; }
        if (!c->peer && req->from >= node) { return false; }
        bool incoming = !c->peer;
        c->peer = req->from;
        struct message reply = {.kind = HELLO, .term = disk.term};
        return !incoming || send_message(c->handle, &reply);
    }
    if (!c->peer || now < isolated) { return c->peer != 0; }
    if (req->term > disk.term) { follower(req->term, now); }
    if (failed) { return false; }
    struct message reply = {.term = disk.term};
    if (req->kind == VOTE) {
        reply.kind = VOTE_REPLY;
        uint32_t last = term_at(disk.count);
        if (req->term == disk.term && (!disk.vote || disk.vote == req->from) &&
            (req->previous_term > last || (req->previous_term == last && req->index >= disk.count))) {
            disk.vote = req->from;
            deadline(now);
            reply.ok = durable();
        }
        return !failed && send_message(c->handle, &reply);
    }
    if (req->kind == VOTE_REPLY) {
        if (role == CANDIDATE && req->term == disk.term && req->ok) {
            votes |= 1u << req->from;
            if (votes & (votes - 1)) { become_leader(now); }
        }
        return !failed;
    }
    if (req->kind == APPEND) {
        reply.kind = APPEND_REPLY;
        reply.commit = req->index;
        append_reply(&reply, req, now);
        return !failed && send_message(c->handle, &reply);
    }
    if (req->kind == APPEND_REPLY && role == LEADER && req->term == disk.term) {
        if (req->ok && req->index <= disk.count && req->index >= match[c->peer]) {
            match[c->peer] = req->index;
            next[c->peer] = req->index + 1;
            commit();
        } else if (!req->ok && next[c->peer] > match[c->peer] + 1 && req->commit == next[c->peer] - 1) {
            --next[c->peer];
            heartbeat = 0;
        }
    }
    return !failed;
}
static void io(struct connection *c, int64_t now)
{
    int64_t status = uos_tcp_status(c->handle);
    if (status < 0) {
        if (status != UOS_EAGAIN || now - c->started > 2500) { disconnect(c); }
        return;
    }
    if (c->outgoing) {
        struct message hello = {.kind = HELLO, .term = disk.term};
        if (!send_message(c->handle, &hello)) {
            disconnect(c);
            return;
        }
        c->outgoing = false;
    }
    if (c->pending && (disk.commit >= c->pending || role != LEADER || c->pending_term != disk.term)) {
        bool committed = disk.commit >= c->pending && term_at(c->pending) == c->pending_term;
        struct message reply = {
            .kind = RESULT, .ok = committed, .term = disk.term, .index = disk.commit, .commit = leader};
        c->pending = 0;
        if (!send_message(c->handle, &reply)) {
            disconnect(c);
            return;
        }
    }
    if (c->pending) { return; }
    int64_t n = uos_tcp_read(c->handle, (uint8_t *)&c->input + c->received, sizeof(c->input) - c->received);
    if (n == UOS_EAGAIN) { return; }
    if (n <= 0 || (size_t)n > sizeof(c->input) - c->received) {
        disconnect(c);
        return;
    }
    c->received += (size_t)n;
    if (c->received == sizeof(c->input)) {
        c->received = 0;
        if (!process_message(c, &c->input, now)) { disconnect(c); }
    }
}
static struct connection *available(void)
{
    for (unsigned i = 0; i < LINKS; ++i) {
        if (!links[i].handle) { return &links[i]; }
    }
    return NULL;
}
static int daemon(unsigned port)
{
    char lock[DEV_PATH];
    int name_bytes = snprintf(lock, sizeof(lock), "%s.lock", path);
    if (name_bytes <= 0 || (size_t)name_bytes >= sizeof(lock)) { return 2; }
    int64_t lease = uos_open(lock, UOS_WRITE | UOS_CREATE);
    if (lease < 0) {
        uos_puts("uraft: cannot acquire state file lease\n");
        return 1;
    }
    int64_t listener = uos_tcp_listen((uint16_t)port);
    if (listener < 0 || !restore()) {
        if (listener >= 0) { (void)uos_tcp_close((uint64_t)listener); }
        (void)uos_close((uint64_t)lease);
        uos_puts("uraft: listener or persistent state unavailable\n");
        return 1;
    }
    int64_t now = uos_time_ms();
    if (uos_random(&salt, sizeof(salt)) || !salt) { salt = 0x5ba7139u + node; }
    deadline(now);
    printf("uraft: node=%u port=%u restored=%u\n", node, port, disk.commit);
    while (!failed) {
        now = uos_time_ms();
        if (now < isolated) {
            deadline(isolated);
        } else if (role == LEADER && now >= heartbeat) {
            heartbeat_all(now);
        } else if (role != LEADER && now >= election) {
            elect(now);
        }
        struct connection *c = available();
        if (c) {
            int64_t incoming = uos_tcp_accept((uint64_t)listener);
            if (incoming > 0) { *c = (struct connection){.handle = (uint64_t)incoming, .started = now}; }
        }
        for (unsigned i = node + 1; i <= NODES; ++i) {
            if (now < retry[i]) { continue; }
            bool have = false;
            for (unsigned j = 0; j < LINKS; ++j) { have |= links[j].handle && links[j].peer == i; }
            if (have || !(c = available())) { continue; }
            retry[i] = now + 400;
            int64_t outgoing = uos_tcp_open(&peers[i]);
            if (outgoing > 0) {
                *c = (struct connection){.handle = (uint64_t)outgoing, .peer = i, .started = now, .outgoing = true};
            }
        }
        struct uos_event events[LINKS + 1] = {
            {.object = (uint64_t)listener, .source = UOS_EVENT_TCP, .events = UOS_EVENT_READ}};
        unsigned count = 1;
        for (unsigned i = 0; i < LINKS; ++i) {
            c = &links[i];
            if (!c->handle) { continue; }
            io(c, now);
            if (c->handle) {
                events[count++] =
                    (struct uos_event){.object = c->handle, .source = UOS_EVENT_TCP, .events = UOS_EVENT_READ};
            }
        }
        if (uos_event_wait(events, count, 25) < 0) { break; }
    }
    for (unsigned i = 0; i < LINKS; ++i) {
        if (links[i].handle) { disconnect(&links[i]); }
    }
    (void)uos_tcp_close((uint64_t)listener);
    (void)uos_close((uint64_t)lease);
    return failed ? 1 : 0;
}
static bool load_key(const char *path)
{
    size_t bytes;
    return dev_read(path, psk, sizeof(psk), &bytes) && bytes == sizeof(psk);
}
static int control(unsigned argc)
{
    char address[32], port[12], key[DEV_PATH], action[16], argument[VALUE_BYTES];
    struct uos_tcp_peer peer;
    if (argc < 6 || uos_arg(2, address, sizeof(address)) <= 0 || uos_arg(3, port, sizeof(port)) <= 0 ||
        uos_arg(4, key, sizeof(key)) <= 0 || uos_arg(5, action, sizeof(action)) <= 0 ||
        !tls_net_peer(address, port, &peer) || !load_key(key)) {
        return 2;
    }
    struct message request = {0}, result;
    if (argc == 6 && !strcmp(action, "status")) { request.kind = STATUS; }
    if ((argc == 7 && !strcmp(action, "get")) || (argc == 8 && !strcmp(action, "put"))) {
        if (uos_arg(6, request.entry.key, sizeof(request.entry.key)) <= 0 ||
            !word(request.entry.key, sizeof(request.entry.key), true)) {
            return 2;
        }
        request.kind = argc == 8 ? PUT : GET;
        if (argc == 8 &&
            (uos_arg(7, request.entry.value, sizeof(request.entry.value)) <= 0 ||
             !word(request.entry.value, sizeof(request.entry.value), false))) {
            return 2;
        }
    }
    if (argc == 7 && !strcmp(action, "drop") && uos_arg(6, argument, sizeof(argument)) > 0 &&
        text_count(argument, 8000, &request.index)) {
        request.kind = DROP;
    }
    if (!request.kind) { return 2; }
    struct tls_net net = {0};
    if (!tls_net_open(&net, &peer)) { return 1; }
    bool good = send_message(net.socket, &request) &&
        !tcp_read_exact(net.socket, &result, sizeof(result), uos_time_ms() + 4000) && valid(&result) &&
        result.kind == RESULT;
    tls_net_close(&net);
    if (!good) {
        uos_puts("uraft: no authenticated response\n");
        return 1;
    }
    result.entry.value[VALUE_BYTES - 1] = 0;
    printf(
        "uraft: node=%u term=%u commit=%u leader=%u ok=%u value=%s\n", result.from, result.term, result.index,
        result.commit, result.ok, result.entry.value);
    return result.ok == 1 ? 0 : 1;
}
int app_main(void)
{
    char id[12] = {0}, text[72], port[12], key[DEV_PATH];
    unsigned argc = uos_argc(), number;
    if (argc >= 2 && uos_arg(1, id, sizeof(id)) > 0 && !strcmp(id, "ctl")) { return control(argc); }
    if (argc == 6 && text_count(id, NODES, &node) && node && uos_arg(2, port, sizeof(port)) > 0 &&
        text_count(port, 65535, &number) && number && uos_arg(4, path, sizeof(path)) > 0 && dev_data_path(path) &&
        uos_arg(5, key, sizeof(key)) > 0 && load_key(key) && uos_arg(3, text, sizeof(text)) > 0) {
        char *part = text, *comma = strchr(text, ',');
        if (!comma) { return 2; }
        *comma++ = 0;
        for (unsigned i = 1; i <= NODES; ++i) {
            if (i == node) { continue; }
            char *separator = strchr(part, ':');
            if (!separator) { return 2; }
            *separator++ = 0;
            if (!tls_net_peer(part, separator, &peers[i])) { return 2; }
            part = comma;
        }
        return daemon(number);
    }
    uos_puts(
        "Usage: uraft ID PORT PEER-IP:PORT,PEER-IP:PORT /data/STATE KEY\n"
        "       uraft ctl ADDRESS PORT KEY status|get KEY|put KEY VALUE|drop MS\n");
    return 2;
}
